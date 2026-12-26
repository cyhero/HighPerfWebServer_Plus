#pragma once
#include "Buffer.h"
#include "Epoll.h"
#include "FileStore.h"
#include "HttpRequest.h"
#include "ServerConfig.h"
#include "ServerLogger.h"
#include "ServerMetrics.h"
#include "Socket.h"
#include "StaticFileCache.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

// 一条 TCP 连接。只在所属 SubReactor 线程里被访问（one loop per thread），内部不加锁。
// 一个连接同一时刻只处理一个请求：收完请求（含请求体）→ 生成响应 → 写完 → 再处理 Buffer 里的下一个请求（pipeline）。
class HttpConnection {
public:
    HttpConnection(int fd,
                   const ServerConfig& config,
                   std::shared_ptr<ServerMetrics> metrics,
                   std::shared_ptr<ServerLogger> logger,
                   std::shared_ptr<StaticFileCache> fileCache,
                   std::shared_ptr<FileStore> fileStore);
    ~HttpConnection();
    HttpConnection(const HttpConnection&) = delete;
    HttpConnection& operator=(const HttpConnection&) = delete;

    int getFd() const;
    void handleRead(Epoll& ep, int64_t nowMs);
    void handleWrite(Epoll& ep, int64_t nowMs);
    bool isClosed() const;
    bool isIdle(int64_t nowMs, int idleTimeoutMs) const;
    void closeForTimeout();
    int64_t lastActiveMs() const;
    void closeConnection();
    void setNowMs(int64_t nowMs) { cachedNowMs_ = nowMs; }
    void resetForNewFd(int fd, int64_t nowMs);
    bool isPoolable() const { return inputBuffer_.capacity() <= 65536 && outputBuffer_.capacity() <= 65536; }

private:
    enum class State {
        kReadHeader,   // 等请求头
        kReadBody,     // 正在把上传的请求体流式写进临时文件
        kDiscardBody,  // 拒绝了请求但还要把请求体读掉，才能接着处理下一个请求
        kResponding,   // 响应已生成，等写完
    };

    void process();                 // 状态机推进：尽可能多地消费 inputBuffer_
    void route();                   // 请求头到齐后分发
    void consumeUploadBody();
    void finishUpload();
    void abortUpload();
    void armAfterWrite(Epoll& ep);  // 写完一个响应后：继续下一个请求，或者重新关注读事件

    // ---- 各类请求 ----
    void serveStatic(const std::string& path);
    void serveDownload(const std::string& name);
    void serveFileRange(const std::string& fullPath, uint64_t size, time_t mtime, int64_t mtimeNs,
                        const std::string& contentType, const std::string& disposition);
    void serveList();
    void serveInfo();
    void serveDelete(const std::string& name);
    void beginUpload();

    // ---- 响应工具 ----
    bool authorized() const;
    void respond(int code, const std::string& contentType, const std::string& body,
                 const std::string& extraHeaders = "");
    void respondJson(int code, const std::string& json) { respond(code, "application/json; charset=utf-8", json); }
    void respondError(int code, const std::string& message);
    std::string statusLine(int code) const;
    void touchActivity();
    void logAccess(int statusCode, uint64_t bytes);
    static std::string detectMimeType(const std::string& path);

    Socket socket_;
    Buffer inputBuffer_;
    Buffer outputBuffer_;
    HttpRequest request_;
    State state_ = State::kReadHeader;
    bool keepAlive_ = false;
    bool headOnly_ = false;
    bool peerShutdown_ = false;     // 对端已关闭写端（读到 0）：把已收到的请求处理完、响应发完再关
    bool activeTracked_ = true;
    bool writeEventArmed_ = false;

    // 上传
    int uploadFd_ = -1;
    std::string uploadTmp_;
    std::string uploadName_;
    uint64_t bodyRemaining_ = 0;
    uint64_t uploadBytes_ = 0;
    int pendingStatus_ = 0;         // kDiscardBody 结束后要回的状态码
    std::string pendingMessage_;

    // sendfile 发送大文件
    int fileFd_ = -1;
    off_t fileOffset_ = 0;
    off_t fileEnd_ = 0;

    // Zero-copy writev slices (used for cached static files & preformatted literals)
    const char* zcHdrPtr_ = nullptr;
    size_t zcHdrLen_ = 0;
    const char* zcBodyPtr_ = nullptr;
    size_t zcBodyLen_ = 0;
    std::shared_ptr<const StaticFileCache::Entry> zcPin_;

    const ServerConfig& config_;
    std::shared_ptr<ServerMetrics> metrics_;
    std::shared_ptr<ServerLogger> logger_;
    std::shared_ptr<StaticFileCache> fileCache_;
    std::shared_ptr<FileStore> fileStore_;
    int64_t cachedNowMs_ = 0;
    int64_t lastActiveMs_;

    friend class IdleTimerManager;
    HttpConnection* timerPrev_ = nullptr;
    HttpConnection* timerNext_ = nullptr;
    bool inTimerList_ = false;
};
