#pragma once
#include <sys/epoll.h>
#include <vector>
#include <unistd.h>

class Epoll {
private:
    int epfd_;
    std::vector<struct epoll_event> events_;
public:
    Epoll();
    ~Epoll();
    Epoll(const Epoll&) = delete;
    Epoll& operator=(const Epoll&) = delete;

    void addFd(int fd, uint32_t op);
    void modFd(int fd, uint32_t events);
    void delFd(int fd);
    void poll(std::vector<struct epoll_event>& active_events, int timeout = -1);
    int pollEvents(int timeout = -1);
    const struct epoll_event* eventsData() const { return events_.data(); }
};
