#pragma once

#include <cstdint>
#include <vector>

class HttpConnection;

// Single-threaded O(1) intrusive doubly-linked LRU timer list (one per SubReactor).
// All connections share the same idleTimeoutMs_, so expiration order is strictly FIFO by lastActiveMs.
class IdleTimerManager {
public:
    explicit IdleTimerManager(int idleTimeoutMs);

    void touch(HttpConnection* conn);
    void remove(HttpConnection* conn);
    int nextPollTimeoutMs(int64_t nowMs) const;
    void collectExpired(int64_t nowMs, std::vector<HttpConnection*>& out);

    static int64_t nowMs();

private:
    void unlink(HttpConnection* conn);
    void pushBack(HttpConnection* conn);

    int idleTimeoutMs_;
    HttpConnection* head_ = nullptr;
    HttpConnection* tail_ = nullptr;
};
