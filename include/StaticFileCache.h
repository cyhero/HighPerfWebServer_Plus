#pragma once
#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>

class StaticFileCache {
public:
    struct Entry {
        std::string content;
        std::string contentType;
        std::string etag;
        std::string headers;
        std::string headerKeepAlive;
        std::string headerClose;
        time_t mtime = 0;
        uint64_t size = 0;
        int64_t mtimeNs = 0;
        mutable std::atomic<int64_t> checkedAtMs{0};
    };

    StaticFileCache(std::string resourceRoot, size_t maxFileBytes = 512 * 1024, size_t maxTotalBytes = 64u << 20);

    std::shared_ptr<const Entry> get(const std::string& requestPath, const std::string& contentType, bool* tooLarge = nullptr);
    // Lock-free thread-local L1 fast path (1s TTL matching StatCheck interval).
    // Returns a raw pointer valid until the next L1 refresh on this thread; also pins into outPin if needed.
    const Entry* getFast(const std::string& requestPath, const std::string& contentType,
                         int64_t nowMs, std::shared_ptr<const Entry>& outPin, bool* tooLarge = nullptr);
    void warmup(const std::string& requestPath, const std::string& contentType);
    const std::string& root() const { return resourceRoot_; }

    static std::string makeEtag(uint64_t size, int64_t mtimeNs);

private:
    std::shared_ptr<const Entry> loadFile(const std::string& fullPath, const std::string& contentType,
                                          uint64_t size, int64_t mtimeNs, time_t mtime) const;
    std::string resourceRoot_;
    size_t maxFileBytes_;
    size_t maxTotalBytes_;
    size_t totalBytes_ = 0;
    std::shared_mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<const Entry>> cache_;
};
