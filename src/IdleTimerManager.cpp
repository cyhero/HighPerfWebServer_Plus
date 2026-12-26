#include "IdleTimerManager.h"
#include "HttpConnection.h"

#include <algorithm>
#include <chrono>

IdleTimerManager::IdleTimerManager(int idleTimeoutMs)
    : idleTimeoutMs_(idleTimeoutMs) {}

void IdleTimerManager::unlink(HttpConnection* conn) {
    if (!conn || !conn->inTimerList_) {
        return;
    }
    HttpConnection* prev = conn->timerPrev_;
    HttpConnection* next = conn->timerNext_;
    if (prev) {
        prev->timerNext_ = next;
    } else {
        head_ = next;
    }
    if (next) {
        next->timerPrev_ = prev;
    } else {
        tail_ = prev;
    }
    conn->timerPrev_ = nullptr;
    conn->timerNext_ = nullptr;
    conn->inTimerList_ = false;
}

void IdleTimerManager::pushBack(HttpConnection* conn) {
    conn->timerPrev_ = tail_;
    conn->timerNext_ = nullptr;
    if (tail_) {
        tail_->timerNext_ = conn;
    } else {
        head_ = conn;
    }
    tail_ = conn;
    conn->inTimerList_ = true;
}

void IdleTimerManager::touch(HttpConnection* conn) {
    if (!conn || idleTimeoutMs_ <= 0 || conn->isClosed()) {
        return;
    }
    if (conn == tail_ && conn->inTimerList_) {
        return;
    }
    if (conn->inTimerList_) {
        unlink(conn);
    }
    pushBack(conn);
}

void IdleTimerManager::remove(HttpConnection* conn) {
    unlink(conn);
}

int IdleTimerManager::nextPollTimeoutMs(int64_t now) const {
    if (idleTimeoutMs_ <= 0 || !head_) {
        return 100;
    }
    const int64_t expireAt = head_->lastActiveMs() + idleTimeoutMs_;
    const int64_t waitMs = expireAt - now;
    if (waitMs <= 0) {
        return 0;
    }
    return static_cast<int>(std::min<int64_t>(waitMs, 100));
}

void IdleTimerManager::collectExpired(int64_t now, std::vector<HttpConnection*>& out) {
    out.clear();
    if (idleTimeoutMs_ <= 0) {
        return;
    }
    while (head_) {
        HttpConnection* conn = head_;
        if (conn->isClosed()) {
            unlink(conn);
            continue;
        }
        if ((now - conn->lastActiveMs()) < idleTimeoutMs_) {
            break;
        }
        unlink(conn);
        out.push_back(conn);
    }
}

int64_t IdleTimerManager::nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
