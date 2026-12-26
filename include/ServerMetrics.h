#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

class ServerMetrics {
public:
    ServerMetrics() : startTime_(std::chrono::steady_clock::now()) {}

    void onAccept() {
        auto& s = shard();
        s.acceptedConnections.fetch_add(1, std::memory_order_relaxed);
        s.activeDelta.fetch_add(1, std::memory_order_relaxed);
    }

    void onClose() {
        shard().activeDelta.fetch_sub(1, std::memory_order_relaxed);
    }

    void onRequest() {
        shard().totalRequests.fetch_add(1, std::memory_order_relaxed);
    }

    void onResponse() {
        shard().totalResponses.fetch_add(1, std::memory_order_relaxed);
    }

    void onClientError() {
        shard().totalClientErrors.fetch_add(1, std::memory_order_relaxed);
    }

    void onServerError() {
        shard().totalServerErrors.fetch_add(1, std::memory_order_relaxed);
    }

    void onTimeoutClose() {
        shard().timeoutCloses.fetch_add(1, std::memory_order_relaxed);
    }

    void addBytesRead(size_t bytes) {
        shard().bytesRead.fetch_add(bytes, std::memory_order_relaxed);
    }

    void addBytesWritten(size_t bytes) {
        shard().bytesWritten.fetch_add(bytes, std::memory_order_relaxed);
    }

    std::string toJson() const {
        const auto uptimeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startTime_).count();

        uint64_t accepted = 0;
        int64_t active = 0;
        uint64_t requests = 0;
        uint64_t responses = 0;
        uint64_t clientErrors = 0;
        uint64_t serverErrors = 0;
        uint64_t timeouts = 0;
        uint64_t bytesRead = 0;
        uint64_t bytesWritten = 0;

        for (const auto& s : shards_) {
            accepted += s.acceptedConnections.load(std::memory_order_relaxed);
            active += s.activeDelta.load(std::memory_order_relaxed);
            requests += s.totalRequests.load(std::memory_order_relaxed);
            responses += s.totalResponses.load(std::memory_order_relaxed);
            clientErrors += s.totalClientErrors.load(std::memory_order_relaxed);
            serverErrors += s.totalServerErrors.load(std::memory_order_relaxed);
            timeouts += s.timeoutCloses.load(std::memory_order_relaxed);
            bytesRead += s.bytesRead.load(std::memory_order_relaxed);
            bytesWritten += s.bytesWritten.load(std::memory_order_relaxed);
        }
        if (active < 0) active = 0;

        std::ostringstream oss;
        oss << "{"
            << "\"uptime_ms\":" << uptimeMs << ","
            << "\"accepted_connections\":" << accepted << ","
            << "\"active_connections\":" << active << ","
            << "\"total_requests\":" << requests << ","
            << "\"total_responses\":" << responses << ","
            << "\"total_client_errors\":" << clientErrors << ","
            << "\"total_server_errors\":" << serverErrors << ","
            << "\"timeout_closes\":" << timeouts << ","
            << "\"bytes_read\":" << bytesRead << ","
            << "\"bytes_written\":" << bytesWritten
            << "}";
        return oss.str();
    }

private:
    static constexpr size_t kNumShards = 64;

    struct alignas(64) Shard {
        std::atomic<uint64_t> acceptedConnections{0};
        std::atomic<int64_t> activeDelta{0};
        std::atomic<uint64_t> totalRequests{0};
        std::atomic<uint64_t> totalResponses{0};
        std::atomic<uint64_t> totalClientErrors{0};
        std::atomic<uint64_t> totalServerErrors{0};
        std::atomic<uint64_t> timeoutCloses{0};
        std::atomic<uint64_t> bytesRead{0};
        std::atomic<uint64_t> bytesWritten{0};
    };

    static size_t threadShardIndex() {
        static std::atomic<size_t> nextIdx{0};
        thread_local const size_t idx = nextIdx.fetch_add(1, std::memory_order_relaxed) & (kNumShards - 1);
        return idx;
    }

    Shard& shard() { return shards_[threadShardIndex()]; }

    std::chrono::steady_clock::time_point startTime_;
    std::array<Shard, kNumShards> shards_{};
};
