#pragma once
// 静态资源缓存：小文件（默认 ≤512KB）整个读进内存，响应头和文件体一次写出；
// 大文件不缓存，由 HttpConnection 用 sendfile 流式发送。
// 失效：每个条目最多每秒 stat 一次，大小或修改时间变了就重新加载（原版加载后永不失效，改了文件也看不到）。
// 并发：8 个子 Reactor 同时读，查找用读写锁的共享锁，互不阻塞。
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
        std::string headers;                         // 预先拼好的 ETag / Last-Modified / Cache-Control 头
        time_t mtime = 0;
        uint64_t size = 0;
        int64_t mtimeNs = 0;
        mutable std::atomic<int64_t> checkedAtMs{0}; // 上次 stat 校验的时间
    };

    StaticFileCache(std::string resourceRoot, size_t maxFileBytes = 512 * 1024, size_t maxTotalBytes = 64u << 20);

    // 返回 nullptr：文件不存在 / 不是普通文件 / 太大不适合缓存（这时 tooLarge=true，调用方改走 sendfile）
    std::shared_ptr<const Entry> get(const std::string& requestPath, const std::string& contentType, bool* tooLarge = nullptr);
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
