#include "Epoll.h"
#include <cerrno>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

Epoll::Epoll() : epfd_(-1), events_(1024) {
    epfd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ == -1) {
        throw std::runtime_error("epoll create error");
    }
}

Epoll::~Epoll() {
    if (epfd_ != -1) {
        close(epfd_);
        epfd_ = -1;
    }
}

void Epoll::addFd(int fd, uint32_t op) {
    struct epoll_event ev {};
    ev.data.fd = fd;
    ev.events = op;
    if (epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) == -1) {
        throw std::runtime_error("epoll add event error");
    }
}

int Epoll::pollEvents(int timeout) {
    const int nfds = epoll_wait(epfd_, events_.data(), static_cast<int>(events_.size()), timeout);
    if (nfds == -1) {
        if (errno == EINTR) {
            return 0;
        }
        throw std::runtime_error("epoll wait error");
    }
    if (static_cast<size_t>(nfds) == events_.size() && events_.size() < 65536) {
        events_.resize(events_.size() * 2);
    }
    return nfds;
}

void Epoll::poll(std::vector<struct epoll_event>& active_events, int timeout) {
    const int nfds = pollEvents(timeout);
    active_events.assign(events_.data(), events_.data() + nfds);
}

void Epoll::modFd(int fd, uint32_t events) {
    struct epoll_event ev {};
    ev.data.fd = fd;
    ev.events = events;
    if (epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) == -1) {
        const int err = errno;
        std::cerr << "[Epoll] modFd failed, fd=" << fd
                  << " errno=" << err
                  << " msg=" << strerror(err) << std::endl;
    }
}

void Epoll::delFd(int fd) {
    if (epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr) == -1) {
        const int err = errno;
        std::cerr << "[Epoll] delFd failed, fd=" << fd
                  << " errno=" << err
                  << " msg=" << strerror(err) << std::endl;
    }
}
