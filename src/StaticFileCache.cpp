#include "StaticFileCache.h"
#include "HttpUtil.h"
#include <chrono>
#include <mutex>
#include <fstream>
#include <sstream>
#include <sys/stat.h>


namespace {
std::string mimeForPath(const std::string& path) {
    const auto dotPos = path.find_last_of('.');
    if (dotPos == std::string::npos) return "application/octet-stream";
    std::string ext = path.substr(dotPos);
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".js") return "application/javascript; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".txt" || ext == ".md" || ext == ".log") return "text/plain; charset=utf-8";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".ico") return "image/x-icon";
    if (ext == ".pdf") return "application/pdf";
    if (ext == ".mp4") return "video/mp4";
    if (ext == ".webm") return "video/webm";
    if (ext == ".mp3") return "audio/mpeg";
    return "application/octet-stream";
}
}  // namespace

StaticFileCache::StaticFileCache(std::string resourceRoot, size_t maxFileBytes, size_t maxTotalBytes)
    : resourceRoot_(std::move(resourceRoot)), maxFileBytes_(maxFileBytes), maxTotalBytes_(maxTotalBytes) {}

std::string StaticFileCache::makeEtag(uint64_t size, int64_t mtimeNs) {
    std::ostringstream oss;
    oss << "W/\"" << std::hex << size << "-" << mtimeNs << "\"";
    return oss.str();
}

std::shared_ptr<const StaticFileCache::Entry> StaticFileCache::get(const std::string& requestPath,
                                                                   const std::string& contentType,
                                                                   bool* tooLarge) {
    if (tooLarge) *tooLarge = false;
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    {   // 快路径：命中且 1 秒内校验过，不做任何系统调用
        std::shared_lock<std::shared_mutex> lock(mutex_);
        auto it = cache_.find(requestPath);
        if (it != cache_.end() && now - it->second->checkedAtMs.load(std::memory_order_relaxed) < 1000) {
            return it->second;
        }
    }
    const std::string fullPath = resourceRoot_ + requestPath;
    struct stat st {};
    if (::stat(fullPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return nullptr;
    }
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    const int64_t mtimeNs = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    if (size > maxFileBytes_) {
        if (tooLarge) *tooLarge = true;
        return nullptr;
    }
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        auto it = cache_.find(requestPath);
        if (it != cache_.end() && it->second->size == size && it->second->mtimeNs == mtimeNs) {
            it->second->checkedAtMs.store(now, std::memory_order_relaxed);
            return it->second;                       // 文件没变，续期
        }
    }
    auto loaded = loadFile(fullPath, contentType, size, mtimeNs, st.st_mtime);
    if (!loaded) return nullptr;
    loaded->checkedAtMs.store(now, std::memory_order_relaxed);
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = cache_.find(requestPath);
    if (it != cache_.end()) {
        totalBytes_ -= it->second->content.size();
        cache_.erase(it);
    }
    if (totalBytes_ + loaded->content.size() <= maxTotalBytes_) {   // 总量满了就不再缓存（仍然正常返回）
        cache_.emplace(requestPath, loaded);
        totalBytes_ += loaded->content.size();
    }
    return loaded;
}

void StaticFileCache::warmup(const std::string& requestPath, const std::string& contentType) {
    get(requestPath, contentType);
}

std::shared_ptr<const StaticFileCache::Entry> StaticFileCache::loadFile(const std::string& fullPath,
                                                                        const std::string& contentType,
                                                                        uint64_t size, int64_t mtimeNs,
                                                                        time_t mtime) const {
    std::ifstream input(fullPath, std::ios::binary);
    if (!input.is_open()) return nullptr;
    std::ostringstream oss;
    oss << input.rdbuf();
    auto entry = std::make_shared<Entry>();
    entry->content = oss.str();
    entry->contentType = contentType.empty() ? mimeForPath(fullPath) : contentType;
    entry->size = size;
    entry->mtimeNs = mtimeNs;
    entry->mtime = mtime;
    entry->etag = makeEtag(size, mtimeNs);
    if (entry->content.size() != size) {        // 读的过程中文件被改了：用实际读到的内容重算
        entry->size = entry->content.size();
        entry->etag = makeEtag(entry->size, mtimeNs);
    }
    entry->headers = "ETag: " + entry->etag + "\r\nLast-Modified: " + http::httpDate(mtime) + "\r\nCache-Control: no-cache\r\n";
    const std::string baseHdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: " + entry->contentType + "\r\n"
        "Content-Length: " + std::to_string(entry->content.size()) + "\r\n"
        + entry->headers;
    entry->headerKeepAlive = baseHdr + "Connection: keep-alive\r\nServer: HighPerfWebServer/3.0 LanShare\r\n\r\n";
    entry->headerClose = baseHdr + "Connection: close\r\nServer: HighPerfWebServer/3.0 LanShare\r\n\r\n";
    return entry;
}

const StaticFileCache::Entry* StaticFileCache::getFast(const std::string& requestPath,
                                                       const std::string& contentType,
                                                       int64_t nowMs,
                                                       std::shared_ptr<const Entry>& outPin,
                                                       bool* tooLarge) {
    struct LocalSlot {
        const StaticFileCache* owner = nullptr;
        std::string path;
        std::shared_ptr<const Entry> entry;
        int64_t cachedAtMs = 0;
    };
    // Tiny 4-slot thread-local direct-mapped L1 cache (zero locks, zero atomics on hit)
    thread_local LocalSlot slots[4];
    const size_t idx = std::hash<std::string>{}(requestPath) & 3;
    auto& slot = slots[idx];
    if (slot.owner == this && slot.entry && slot.path == requestPath && (nowMs - slot.cachedAtMs) < 1000) {
        if (tooLarge) *tooLarge = false;
        // Pin for the caller: another request on this thread may evict this L1 slot
        // while a partially written zero-copy response still points into the entry.
        outPin = slot.entry;
        return slot.entry.get();
    }
    auto fresh = get(requestPath, contentType, tooLarge);
    if (!fresh) {
        if (slot.owner == this && slot.path == requestPath) {
            slot.entry.reset();
        }
        return nullptr;
    }
    slot.owner = this;
    slot.path = requestPath;
    slot.entry = fresh;
    slot.cachedAtMs = nowMs;
    outPin = std::move(fresh);
    return slot.entry.get();
}
