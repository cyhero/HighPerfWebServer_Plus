#pragma once

#include "Epoll.h"
#include "HttpConnection.h"
#include "IdleTimerManager.h"
#include "InetAddress.h"
#include "ServerConfig.h"
#include "ServerLogger.h"
#include "ServerMetrics.h"
#include "Socket.h"
#include "StaticFileCache.h"
#include "FileStore.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

class SubReactor {
public:
    SubReactor(size_t index,
               const ServerConfig& config,
               std::shared_ptr<ServerMetrics> metrics,
               std::shared_ptr<ServerLogger> logger,
               std::shared_ptr<StaticFileCache> fileCache,
               std::shared_ptr<FileStore> fileStore);
    ~SubReactor();

    SubReactor(const SubReactor&) = delete;
    SubReactor& operator=(const SubReactor&) = delete;

    bool enableReusePortAcceptor(const InetAddress& addr);
    void start();
    void stop();
    void enqueueConnection(int clientFd);

private:
    void run();
    void acceptLoop(int64_t nowMs);
    void attachClientFd(int clientFd, int64_t nowMs);
    void recycleConnection(int fd);
    void processPendingConnections(int64_t nowMs);
    void processExpiredConnections(int64_t nowMs);
    void handleWakeup();
    void wakeup();

    size_t index_;
    ServerConfig config_;
    std::shared_ptr<ServerMetrics> metrics_;
    std::shared_ptr<ServerLogger> logger_;
    std::shared_ptr<StaticFileCache> fileCache_;
    std::shared_ptr<FileStore> fileStore_;
    Epoll epoll_;
    IdleTimerManager timerManager_;
    std::unique_ptr<Socket> listenSocket_;
    int listenFd_ = -1;
    int wakeFd_;
    std::mutex pendingMutex_;
    std::queue<int> pendingConnections_;
    std::atomic<bool> hasPending_{false};
    std::atomic<bool> wakePending_{false};
    std::vector<std::unique_ptr<HttpConnection>> connections_;
    std::vector<std::unique_ptr<HttpConnection>> connPool_;
    std::vector<HttpConnection*> expiredBuf_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};
