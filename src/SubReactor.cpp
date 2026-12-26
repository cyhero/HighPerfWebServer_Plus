#include "SubReactor.h"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <sys/eventfd.h>
#include <unistd.h>

namespace {
constexpr uint64_t kWakeSignal = 1;
constexpr size_t kMaxConnPoolSize = 256;
}

SubReactor::SubReactor(size_t index,
                       const ServerConfig& config,
                       std::shared_ptr<ServerMetrics> metrics,
                       std::shared_ptr<ServerLogger> logger,
                       std::shared_ptr<StaticFileCache> fileCache,
                       std::shared_ptr<FileStore> fileStore)
    : index_(index),
      config_(config),
      metrics_(std::move(metrics)),
      logger_(std::move(logger)),
      fileCache_(std::move(fileCache)),
      fileStore_(std::move(fileStore)),
      epoll_(),
      timerManager_(config_.idleTimeoutMs),
      wakeFd_(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)),
      connections_(4096) {
    if (wakeFd_ == -1) {
        throw std::runtime_error("eventfd create error");
    }
    epoll_.addFd(wakeFd_, EPOLLIN | EPOLLET);
    connPool_.reserve(256);
}

SubReactor::~SubReactor() {
    stop();
    if (wakeFd_ != -1) {
        close(wakeFd_);
        wakeFd_ = -1;
    }
}

bool SubReactor::enableReusePortAcceptor(const InetAddress& addr) {
#ifdef SO_REUSEPORT
    try {
        auto sock = std::make_unique<Socket>();
        sock->bind(addr, /*reusePort=*/true);
        sock->listen();
        sock->setNonBlocking();
        const int fd = sock->getFd();
        epoll_.addFd(fd, EPOLLIN | EPOLLET);
        listenFd_ = fd;
        listenSocket_ = std::move(sock);
        return true;
    } catch (...) {
        listenFd_ = -1;
        listenSocket_.reset();
        return false;
    }
#else
    (void)addr;
    return false;
#endif
}

void SubReactor::start() {
    running_.store(true);
    thread_ = std::thread([this]() { run(); });
}

void SubReactor::stop() {
    const bool wasRunning = running_.exchange(false);
    if (wasRunning) {
        wakeup();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

void SubReactor::enqueueConnection(int clientFd) {
    bool shouldWake = false;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        shouldWake = pendingConnections_.empty();
        pendingConnections_.push(clientFd);
        hasPending_.store(true, std::memory_order_release);
    }
    if (shouldWake && !wakePending_.exchange(true, std::memory_order_acq_rel)) {
        wakeup();
    }
}

void SubReactor::attachClientFd(int clientFd, int64_t nowMs) {
    if (clientFd < 0) return;
    if (static_cast<size_t>(clientFd) >= connections_.size()) {
        connections_.resize(static_cast<size_t>(clientFd) + 1024);
    }
    if (connections_[clientFd]) {
        timerManager_.remove(connections_[clientFd].get());
        connections_[clientFd]->closeConnection();
        recycleConnection(clientFd);
    }

    std::unique_ptr<HttpConnection> conn;
    if (!connPool_.empty()) {
        conn = std::move(connPool_.back());
        connPool_.pop_back();
        conn->resetForNewFd(clientFd, nowMs);
    } else {
        conn = std::make_unique<HttpConnection>(clientFd, config_, metrics_, logger_, fileCache_, fileStore_);
        conn->setNowMs(nowMs);
    }
    HttpConnection* raw = conn.get();
    epoll_.addFd(clientFd, EPOLLIN | EPOLLET | EPOLLRDHUP);
    connections_[clientFd] = std::move(conn);
    timerManager_.touch(raw);
}

void SubReactor::recycleConnection(int fd) {
    auto conn = std::move(connections_[fd]);
    if (conn && conn->isPoolable() && connPool_.size() < kMaxConnPoolSize) {
        connPool_.push_back(std::move(conn));
    }
}

void SubReactor::acceptLoop(int64_t nowMs) {
    if (!listenSocket_) return;
    while (true) {
        InetAddress clientAddr;
        const int clientFd = listenSocket_->acceptNonBlocking(clientAddr);
        if (clientFd == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (logger_) {
                logger_->warn("accept failed: " + std::string(std::strerror(errno)));
            }
            break;
        }
        if (metrics_) {
            metrics_->onAccept();
        }
        attachClientFd(clientFd, nowMs);
    }
}

void SubReactor::run() {
    if (logger_) {
        logger_->info("sub reactor #" + std::to_string(index_) + " started");
    }

    int64_t nowMs = IdleTimerManager::nowMs();
    while (running_.load(std::memory_order_relaxed)) {
        processExpiredConnections(nowMs);

        const int nfds = epoll_.pollEvents(timerManager_.nextPollTimeoutMs(nowMs));
        nowMs = IdleTimerManager::nowMs();
        const epoll_event* events = epoll_.eventsData();

        for (int i = 0; i < nfds; ++i) {
            const auto& event = events[i];
            const int fd = event.data.fd;
            if (fd == listenFd_) {
                acceptLoop(nowMs);
                continue;
            }
            if (fd == wakeFd_) {
                handleWakeup();
                if (hasPending_.load(std::memory_order_acquire)) {
                    processPendingConnections(nowMs);
                }
                continue;
            }

            if (fd < 0 || static_cast<size_t>(fd) >= connections_.size() || !connections_[fd]) {
                continue;
            }

            HttpConnection* conn = connections_[fd].get();
            if ((event.events & EPOLLERR) || ((event.events & EPOLLHUP) && !(event.events & EPOLLIN))) {
                timerManager_.remove(conn);
                epoll_.delFd(fd);
                conn->closeConnection();
                recycleConnection(fd);
                continue;
            }

            if (event.events & (EPOLLIN | EPOLLRDHUP)) {
                conn->handleRead(epoll_, nowMs);
            }
            if (!conn->isClosed() && (event.events & EPOLLOUT)) {
                conn->handleWrite(epoll_, nowMs);
            }

            if (conn->isClosed()) {
                timerManager_.remove(conn);
                recycleConnection(fd);
                continue;
            }
            timerManager_.touch(conn);
        }

        if (hasPending_.load(std::memory_order_acquire)) {
            processPendingConnections(nowMs);
        }
    }

    for (auto& conn : connections_) {
        if (conn) {
            timerManager_.remove(conn.get());
            conn->closeConnection();
            conn.reset();
        }
    }
    connPool_.clear();

    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        while (!pendingConnections_.empty()) {
            const int pendingFd = pendingConnections_.front();
            pendingConnections_.pop();
            ::close(pendingFd);
            if (metrics_) {
                metrics_->onClose();
            }
        }
        hasPending_.store(false, std::memory_order_release);
    }

    if (logger_) {
        logger_->info("sub reactor #" + std::to_string(index_) + " stopped");
    }
}

void SubReactor::processPendingConnections(int64_t nowMs) {
    std::queue<int> localQueue;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        std::swap(localQueue, pendingConnections_);
        hasPending_.store(false, std::memory_order_release);
    }

    while (!localQueue.empty()) {
        const int clientFd = localQueue.front();
        localQueue.pop();
        attachClientFd(clientFd, nowMs);
    }

    wakePending_.store(false, std::memory_order_release);
    if (hasPending_.load(std::memory_order_acquire) && !wakePending_.exchange(true, std::memory_order_acq_rel)) {
        wakeup();
    }
}

void SubReactor::processExpiredConnections(int64_t nowMs) {
    timerManager_.collectExpired(nowMs, expiredBuf_);
    for (HttpConnection* conn : expiredBuf_) {
        const int fd = conn->getFd();
        if (fd < 0 || static_cast<size_t>(fd) >= connections_.size()) {
            continue;
        }
        epoll_.delFd(fd);
        conn->closeForTimeout();
        recycleConnection(fd);
    }
}

void SubReactor::handleWakeup() {
    uint64_t counter = 0;
    while (true) {
        const ssize_t n = read(wakeFd_, &counter, sizeof(counter));
        if (n == sizeof(counter)) {
            continue;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        if (n == -1 && errno == EINTR) {
            continue;
        }
        break;
    }
    wakePending_.store(false, std::memory_order_release);
}

void SubReactor::wakeup() {
    uint64_t signal = kWakeSignal;
    const ssize_t n = write(wakeFd_, &signal, sizeof(signal));
    if (n == -1 && errno != EAGAIN) {
        if (logger_) {
            logger_->warn("sub reactor #" + std::to_string(index_) +
                          " wakeup failed: " + std::strerror(errno));
        }
    }
}
