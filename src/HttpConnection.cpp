#include "HttpConnection.h"
#include "HttpUtil.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sstream>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <charconv>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

namespace {
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 路径里只要有一段是 ".."，就是目录穿越（不能简单查子串 ".."：a..b.txt 是合法文件名）
bool hasDotDotSegment(const std::string& path) {
    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        if (slash == std::string::npos) slash = path.size();
        if (path.compare(start, slash - start, "..") == 0 && slash - start == 2) return true;
        start = slash + 1;
    }
    return false;
}

// 解析单个 Range：bytes=a-b / bytes=a- / bytes=-n。成功返回 true，[start,end] 闭区间。
// 多段 Range（bytes=0-1,5-6）不支持，按"忽略 Range、返回整个文件"处理（RFC 允许）。
enum class RangeResult { kNone, kOk, kUnsatisfiable };
RangeResult parseRange(const std::string& header, uint64_t size, uint64_t& start, uint64_t& end) {
    if (header.rfind("bytes=", 0) != 0) return RangeResult::kNone;
    const std::string spec = header.substr(6);
    if (spec.find(',') != std::string::npos) return RangeResult::kNone;
    const size_t dash = spec.find('-');
    if (dash == std::string::npos) return RangeResult::kNone;
    const std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
    auto isNum = [](const std::string& s) {
        return !s.empty() && s.size() <= 19 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
    };
    if (a.empty()) {                                   // bytes=-n：最后 n 个字节
        if (!isNum(b)) return RangeResult::kNone;
        const uint64_t n = std::stoull(b);
        if (n == 0 || size == 0) return RangeResult::kUnsatisfiable;
        start = n >= size ? 0 : size - n;
        end = size - 1;
        return RangeResult::kOk;
    }
    if (!isNum(a) || (!b.empty() && !isNum(b))) return RangeResult::kNone;
    start = std::stoull(a);
    end = b.empty() ? (size ? size - 1 : 0) : std::stoull(b);
    if (start >= size) return RangeResult::kUnsatisfiable;
    if (end < start) return RangeResult::kNone;
    if (end >= size) end = size - 1;
    return RangeResult::kOk;
}

const char* reason(int code) {
    switch (code) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 206: return "Partial Content";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 416: return "Range Not Satisfiable";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 507: return "Insufficient Storage";
    default: return "Unknown";
    }
}
}  // namespace

HttpConnection::HttpConnection(int fd,
                               const ServerConfig& config,
                               std::shared_ptr<ServerMetrics> metrics,
                               std::shared_ptr<ServerLogger> logger,
                               std::shared_ptr<StaticFileCache> fileCache,
                               std::shared_ptr<FileStore> fileStore)
    : socket_(fd),
      config_(config),
      metrics_(std::move(metrics)),
      logger_(std::move(logger)),
      fileCache_(std::move(fileCache)),
      fileStore_(std::move(fileStore)),
      cachedNowMs_(nowMs()),
      lastActiveMs_(cachedNowMs_) {
    // accept4 already sets SOCK_NONBLOCK | SOCK_CLOEXEC; skip redundant fcntl syscalls.
    int one = 1;
    ::setsockopt(socket_.getFd(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

void HttpConnection::resetForNewFd(int fd, int64_t nowMsVal) {
    abortUpload();
    if (fileFd_ != -1) {
        ::close(fileFd_);
        fileFd_ = -1;
    }
    socket_.reset(fd);
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    inputBuffer_.retrieveAll();
    outputBuffer_.retrieveAll();
    request_.init();
    state_ = State::kReadHeader;
    keepAlive_ = false;
    headOnly_ = false;
    peerShutdown_ = false;
    activeTracked_ = true;
    writeEventArmed_ = false;
    uploadFd_ = -1;
    uploadTmp_.clear();
    uploadName_.clear();
    bodyRemaining_ = 0;
    uploadBytes_ = 0;
    pendingStatus_ = 0;
    pendingMessage_.clear();
    fileOffset_ = 0;
    fileEnd_ = 0;
    zcHdrPtr_ = nullptr;
    zcHdrLen_ = 0;
    zcBodyPtr_ = nullptr;
    zcBodyLen_ = 0;
    zcPin_.reset();
    cachedNowMs_ = nowMsVal;
    lastActiveMs_ = nowMsVal;
    timerPrev_ = nullptr;
    timerNext_ = nullptr;
    inTimerList_ = false;
}

HttpConnection::~HttpConnection() {
    abortUpload();
    if (fileFd_ != -1) {
        ::close(fileFd_);
        fileFd_ = -1;
    }
    if (activeTracked_ && metrics_) {
        metrics_->onClose();
        activeTracked_ = false;
    }
}

int HttpConnection::getFd() const { return socket_.getFd(); }
bool HttpConnection::isClosed() const { return socket_.getFd() == -1; }
int64_t HttpConnection::lastActiveMs() const { return lastActiveMs_; }

bool HttpConnection::isIdle(int64_t nowMsValue, int idleTimeoutMs) const {
    return socket_.getFd() != -1 && idleTimeoutMs > 0 &&
           (nowMsValue - lastActiveMs_) >= idleTimeoutMs;
}

void HttpConnection::closeForTimeout() {
    if (metrics_) metrics_->onTimeoutClose();
    if (logger_) logger_->warn("closed idle connection fd=" + std::to_string(socket_.getFd()));
    closeConnection();
}

void HttpConnection::closeConnection() {
    abortUpload();                                     // 上传到一半断开：删掉临时文件
    zcHdrPtr_ = nullptr;
    zcHdrLen_ = 0;
    zcBodyPtr_ = nullptr;
    zcBodyLen_ = 0;
    zcPin_.reset();
    if (fileFd_ != -1) {
        ::close(fileFd_);
        fileFd_ = -1;
    }
    if (socket_.getFd() != -1) {
        socket_.close();
        if (activeTracked_ && metrics_) {
            metrics_->onClose();
            activeTracked_ = false;
        }
    }
}

void HttpConnection::touchActivity() { lastActiveMs_ = cachedNowMs_ ? cachedNowMs_ : nowMs(); }

// ======================= 读 =======================

void HttpConnection::handleRead(Epoll& ep, int64_t nowMsVal) {
    cachedNowMs_ = nowMsVal;
    int saveErrno = 0;
    while (true) {
        const ssize_t len = inputBuffer_.readFd(socket_.getFd(), &saveErrno);
        if (len > 0) {
            if (metrics_) metrics_->addBytesRead(static_cast<size_t>(len));
            touchActivity();
            // 上传时边读边落盘，避免一次 ET 通知里把好几 MB 都堆在内存里
            if (state_ == State::kReadBody && inputBuffer_.readableBytes() >= (1u << 20)) consumeUploadBody();
            if (isClosed()) return;
            continue;
        }
        if (len == 0) {                    // 对端关闭了写端（FIN）。原版在这里直接关连接，已读到的请求就丢了
            peerShutdown_ = true;
            break;
        }
        if (saveErrno == EAGAIN || saveErrno == EWOULDBLOCK) break;
        if (saveErrno == EINTR) continue;
        closeConnection();
        return;
    }

    process();
    if (isClosed()) return;
    if (state_ == State::kResponding) {
        handleWrite(ep, nowMsVal);
        return;
    }
    if (peerShutdown_) {                   // 对端不会再发数据了，而请求还没收全：只能关
        closeConnection();
        return;
    }
}

void HttpConnection::process() {
    while (!isClosed()) {
        switch (state_) {
        case State::kReadHeader: {
            if (inputBuffer_.readableBytes() == 0) return;
            const auto r = request_.parse(inputBuffer_, config_.maxHeaderBytes);
            if (r == HttpRequest::ParseResult::kNeedMore) return;
            if (r == HttpRequest::ParseResult::kTooLarge) {
                keepAlive_ = false;
                respondError(431, "request header too large");
                return;
            }
            if (r == HttpRequest::ParseResult::kBad) {
                keepAlive_ = false;
                respondError(400, "bad request");
                return;
            }
            route();
            break;                          // 可能进入了 kReadBody，继续循环消费已收到的请求体
        }
        case State::kReadBody:
            consumeUploadBody();
            if (state_ != State::kReadBody) break;
            if (bodyRemaining_ == 0) {
                finishUpload();
                break;
            }
            return;                         // 等更多数据
        case State::kDiscardBody: {
            const uint64_t n = std::min<uint64_t>(inputBuffer_.readableBytes(), bodyRemaining_);
            inputBuffer_.retrieve(static_cast<size_t>(n));
            bodyRemaining_ -= n;
            if (bodyRemaining_ > 0) return;
            respondError(pendingStatus_, pendingMessage_);
            break;
        }
        case State::kResponding:
            return;
        }
    }
}

// ======================= 路由 =======================

void HttpConnection::route() {
    keepAlive_ = request_.isKeepAlive();
    const std::string& method = request_.method();
    headOnly_ = method == "HEAD";
    if (metrics_) metrics_->onRequest();

    if (request_.isChunked()) {             // 不支持分块上传：请求体边界无法确定，只能回错误并关连接
        keepAlive_ = false;
        respondError(411, "chunked transfer encoding is not supported; send Content-Length");
        return;
    }
    if (!request_.contentLengthValid()) {
        keepAlive_ = false;
        respondError(400, "invalid Content-Length");
        return;
    }

    const std::string& path = request_.path();
    if (hasDotDotSegment(path)) {
        keepAlive_ = keepAlive_ && request_.contentLength() == 0;
        respondError(403, "forbidden");
        return;
    }

    if (method == "POST" && path == "/api/upload") {
        beginUpload();
        return;
    }

    // 其余请求都不应该带请求体；如果带了，回完响应就关连接（不去猜请求体有多长）
    if (request_.contentLength() > 0) keepAlive_ = false;

    if (method == "GET" || method == "HEAD") {
        if (path == "/healthz" && !headOnly_) {
            static constexpr char kHealthzKA[] =
                "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 3\r\n"
                "Connection: keep-alive\r\nServer: HighPerfWebServer/3.0 LanShare\r\n\r\nok\n";
            static constexpr char kHealthzClose[] =
                "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: 3\r\n"
                "Connection: close\r\nServer: HighPerfWebServer/3.0 LanShare\r\n\r\nok\n";
            if (keepAlive_) {
                zcHdrPtr_ = kHealthzKA;
                zcHdrLen_ = sizeof(kHealthzKA) - 1;
            } else {
                zcHdrPtr_ = kHealthzClose;
                zcHdrLen_ = sizeof(kHealthzClose) - 1;
            }
            zcBodyPtr_ = nullptr;
            zcBodyLen_ = 0;
            state_ = State::kResponding;
            touchActivity();
            if (metrics_) metrics_->onResponse();
            logAccess(200, 3);
            return;
        }
        if (path == "/healthz") { respond(200, "text/plain; charset=utf-8", "ok\n"); return; }
        if (path == "/metrics") { respondJson(200, metrics_ ? metrics_->toJson() : "{}"); return; }
        if (path == "/api/info") { serveInfo(); return; }
        if (path == "/api/files") { serveList(); return; }
        if (path.rfind("/d/", 0) == 0) { serveDownload(path.substr(3)); return; }
        serveStatic(path);
        return;
    }
    if (method == "DELETE" && path.rfind("/api/files/", 0) == 0) {
        serveDelete(path.substr(11));
        return;
    }
    respond(405, "application/json; charset=utf-8", "{\"error\":\"method not allowed\"}\n",
            "Allow: GET, HEAD, POST, DELETE\r\n");
}

bool HttpConnection::authorized() const {
    if (config_.token.empty()) return true;
    if (request_.header("x-token") == config_.token) return true;
    if (request_.query("token") == config_.token) return true;
    const std::string cookie = request_.header("cookie");
    const std::string want = "lanshare_token=" + http::urlEncode(config_.token);
    size_t pos = 0;
    while ((pos = cookie.find(want, pos)) != std::string::npos) {
        const size_t end = pos + want.size();
        const bool startOk = pos == 0 || cookie[pos - 1] == ' ' || cookie[pos - 1] == ';';
        const bool endOk = end == cookie.size() || cookie[end] == ';';
        if (startOk && endOk) return true;
        pos = end;
    }
    return false;
}

// ======================= 上传 =======================

void HttpConnection::beginUpload() {
    const uint64_t len = request_.contentLength();
    auto reject = [&](int code, const std::string& msg) {
        // 拒绝后要么把请求体读掉（连接可复用），要么直接回错误并关闭连接。
        // 带 Expect: 100-continue 的客户端在等我们点头，根本不会发请求体，绝不能去等它
        if (len == 0) {
            respondError(code, msg);
        } else if (len <= (64u << 10) && http::toLower(request_.header("expect")) != "100-continue") {
            // 请求体很小、并且客户端没有在等 100 Continue：读掉它，连接可以继续复用
            state_ = State::kDiscardBody;
            bodyRemaining_ = len;
            pendingStatus_ = code;
            pendingMessage_ = msg;
        } else {
            keepAlive_ = false;
            respondError(code, msg);
        }
    };
    if (!authorized()) { reject(401, "token required"); return; }
    if (!request_.hasHeader("content-length")) { keepAlive_ = false; respondError(411, "Content-Length required"); return; }
    if (len > config_.maxUploadBytes) {
        reject(413, "file too large (limit " + std::to_string(config_.maxUploadBytes >> 20) + " MB)");
        return;
    }
    const std::string name = http::sanitizeFilename(request_.query("name"));
    if (name.empty()) { reject(400, "missing or invalid ?name="); return; }
    if (len + (64u << 20) > fileStore_->freeBytes()) { reject(507, "not enough disk space"); return; }

    uploadFd_ = fileStore_->createTemp(uploadTmp_);
    if (uploadFd_ < 0) { reject(500, "cannot create temp file"); return; }
    uploadName_ = name;
    bodyRemaining_ = len;
    uploadBytes_ = 0;
    state_ = State::kReadBody;

    // curl 等客户端上传大文件前会先发 Expect: 100-continue，等服务器同意再发请求体
    if (http::toLower(request_.header("expect")) == "100-continue") {
        static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
        ::send(socket_.getFd(), kContinue, sizeof kContinue - 1, MSG_NOSIGNAL);
    }
}

void HttpConnection::consumeUploadBody() {
    if (state_ != State::kReadBody) return;
    size_t n = static_cast<size_t>(std::min<uint64_t>(inputBuffer_.readableBytes(), bodyRemaining_));
    const char* p = inputBuffer_.peek();
    size_t left = n;
    while (left > 0) {
        const ssize_t w = ::write(uploadFd_, p, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            abortUpload();
            keepAlive_ = false;             // 请求体没读完，连接无法复用
            respondError(err == ENOSPC ? 507 : 500, std::string("write failed: ") + std::strerror(err));
            return;
        }
        p += w;
        left -= static_cast<size_t>(w);
    }
    inputBuffer_.retrieve(n);
    bodyRemaining_ -= n;
    uploadBytes_ += n;
}

void HttpConnection::finishUpload() {
    ::close(uploadFd_);
    uploadFd_ = -1;
    std::string finalName;
    if (!fileStore_->commit(uploadTmp_, uploadName_, finalName)) {
        fileStore_->abort(uploadTmp_);
        uploadTmp_.clear();
        respondError(500, "cannot save file");
        return;
    }
    uploadTmp_.clear();
    if (logger_) logger_->info("uploaded " + finalName + " bytes=" + std::to_string(uploadBytes_));
    respondJson(201, "{\"name\":\"" + http::jsonEscape(finalName) + "\",\"size\":" + std::to_string(uploadBytes_) + "}\n");
}

void HttpConnection::abortUpload() {
    if (uploadFd_ != -1) {
        ::close(uploadFd_);
        uploadFd_ = -1;
    }
    if (!uploadTmp_.empty() && fileStore_) {
        fileStore_->abort(uploadTmp_);
        uploadTmp_.clear();
    }
}

// ======================= 下载 / 静态资源 =======================

void HttpConnection::serveStatic(const std::string& rawPath) {
    static const std::string kIndexPath = "/index.html";
    const std::string& path = rawPath == "/" ? kIndexPath : rawPath;
    bool tooLarge = false;
    std::shared_ptr<const StaticFileCache::Entry> pin;
    // Empty content type: the cache derives the MIME type only when it actually loads the file,
    // so L1/L2 hits skip detectMimeType's extension copy + lowercase allocation.
    const StaticFileCache::Entry* entry =
        fileCache_ ? fileCache_->getFast(path, std::string(), cachedNowMs_, pin, &tooLarge) : nullptr;
    if (entry) {
        if (request_.header("if-none-match") == entry->etag) {
            respond(304, "", "", "ETag: " + entry->etag + "\r\n");
            return;
        }
        // Zero-copy: send the cache entry's preformatted header and body with writev.
        // pin keeps the entry alive across partial writes / EPOLLOUT.
        const std::string& hdr = keepAlive_ ? entry->headerKeepAlive : entry->headerClose;
        zcHdrPtr_ = hdr.data();
        zcHdrLen_ = hdr.size();
        if (!headOnly_ && !entry->content.empty()) {
            zcBodyPtr_ = entry->content.data();
            zcBodyLen_ = entry->content.size();
        } else {
            zcBodyPtr_ = nullptr;
            zcBodyLen_ = 0;
        }
        zcPin_ = std::move(pin);
        state_ = State::kResponding;
        touchActivity();
        if (metrics_) metrics_->onResponse();
        logAccess(200, entry->content.size());
        return;
    }
    if (tooLarge) {                         // 大的静态文件：不进缓存，走 sendfile
        const std::string full = fileCache_->root() + path;
        struct stat st {};
        if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            const int64_t ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
            serveFileRange(full, static_cast<uint64_t>(st.st_size), st.st_mtime, ns, detectMimeType(path), "");
            return;
        }
    }
    respondError(404, "not found");
}

void HttpConnection::serveDownload(const std::string& rawName) {
    if (!authorized()) { respondError(401, "token required"); return; }
    FileStore::Info info;
    if (rawName != http::sanitizeFilename(rawName) || !fileStore_->stat(rawName, info)) {
        respondError(404, "no such file");
        return;
    }
    const bool inlineView = request_.query("inline") == "1";
    // filename* 用 RFC 5987 编码，中文文件名下载后不乱码；filename 给老客户端一个 ASCII 兜底
    std::string asciiName;
    for (unsigned char c : info.name) asciiName.push_back(c < 0x80 && c != '"' && c != '\\' ? static_cast<char>(c) : '_');
    const std::string disposition = std::string(inlineView ? "inline" : "attachment") +
                                    "; filename=\"" + asciiName + "\"; filename*=UTF-8''" + http::urlEncode(info.name);
    serveFileRange(fileStore_->pathOf(info.name), info.size, info.mtime, info.mtimeNs,
                   inlineView ? detectMimeType(info.name) : "application/octet-stream", disposition);
}

void HttpConnection::serveFileRange(const std::string& fullPath, uint64_t size, time_t mtime, int64_t mtimeNs,
                                    const std::string& contentType, const std::string& disposition) {
    const std::string etag = StaticFileCache::makeEtag(size, mtimeNs);
    std::string common = "ETag: " + etag + "\r\nLast-Modified: " + http::httpDate(mtime) + "\r\nAccept-Ranges: bytes\r\n";
    if (!disposition.empty()) common += "Content-Disposition: " + disposition + "\r\n";

    if (request_.header("if-none-match") == etag) {
        respond(304, "", "", common);
        return;
    }
    uint64_t start = 0, end = size ? size - 1 : 0;
    int code = 200;
    const std::string rangeHeader = request_.header("range");
    const std::string ifRange = request_.header("if-range");
    if (!rangeHeader.empty() && (ifRange.empty() || ifRange == etag)) {   // If-Range 不匹配：文件变了，返回整个文件
        const auto rr = parseRange(rangeHeader, size, start, end);
        if (rr == RangeResult::kUnsatisfiable) {
            respond(416, "text/plain; charset=utf-8", "range not satisfiable\n",
                    "Content-Range: bytes */" + std::to_string(size) + "\r\n");
            return;
        }
        if (rr == RangeResult::kOk) code = 206;
        else { start = 0; end = size ? size - 1 : 0; }
    }
    const uint64_t length = size == 0 ? 0 : end - start + 1;
    if (code == 206) common += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(size) + "\r\n";

    int fd = -1;
    if (!headOnly_ && length > 0) {
        fd = ::open(fullPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            respondError(500, "cannot open file");
            return;
        }
    }
    std::ostringstream h;
    h << "HTTP/1.1 " << code << " " << reason(code) << "\r\n"
      << "Content-Type: " << contentType << "\r\n"
      << "Content-Length: " << length << "\r\n"
      << common
      << "Connection: " << (keepAlive_ ? "keep-alive" : "close") << "\r\n"
      << "Server: HighPerfWebServer/3.0 LanShare\r\n\r\n";
    outputBuffer_.append(h.str());
    if (fd >= 0) {
        fileFd_ = fd;
        fileOffset_ = static_cast<off_t>(start);
        fileEnd_ = static_cast<off_t>(start + length);
    }
    state_ = State::kResponding;
    touchActivity();
    if (metrics_) metrics_->onResponse();
    logAccess(code, length);
}

void HttpConnection::serveList() {
    if (!authorized()) { respondError(401, "token required"); return; }
    std::ostringstream o;
    o << "{\"files\":[";
    bool first = true;
    for (const auto& f : fileStore_->list()) {
        if (!first) o << ",";
        first = false;
        o << "{\"name\":\"" << http::jsonEscape(f.name) << "\",\"size\":" << f.size << ",\"mtime\":" << f.mtime << "}";
    }
    o << "],\"free\":" << fileStore_->freeBytes() << "}\n";
    respondJson(200, o.str());
}

void HttpConnection::serveInfo() {
    char buf[256];
    const int n = std::snprintf(
        buf, sizeof(buf),
        "{\"app\":\"LanShare\",\"version\":\"3.0\",\"maxUploadBytes\":%llu,\"needToken\":%s,\"authorized\":%s}\n",
        static_cast<unsigned long long>(config_.maxUploadBytes),
        config_.token.empty() ? "false" : "true",
        authorized() ? "true" : "false");
    respondJson(200, std::string(buf, n > 0 ? static_cast<size_t>(n) : 0));
}

void HttpConnection::serveDelete(const std::string& rawName) {
    if (!authorized()) { respondError(401, "token required"); return; }
    if (rawName != http::sanitizeFilename(rawName) || !fileStore_->remove(rawName)) {
        respondError(404, "no such file");
        return;
    }
    if (logger_) logger_->info("deleted " + rawName);
    respondJson(200, "{\"ok\":true}\n");
}

// ======================= 响应 =======================

std::string HttpConnection::statusLine(int code) const {
    return "HTTP/1.1 " + std::to_string(code) + " " + reason(code) + "\r\n";
}

void HttpConnection::respond(int code, const std::string& contentType, const std::string& body,
                             const std::string& extraHeaders) {
    char hbuf[512];
    char* p = hbuf;
    auto appendRaw = [&](const char* s, size_t n) {
        if (static_cast<size_t>(p - hbuf) + n <= sizeof(hbuf)) {
            std::memcpy(p, s, n);
            p += n;
        } else {
            if (p != hbuf) {
                outputBuffer_.append(hbuf, static_cast<size_t>(p - hbuf));
                p = hbuf;
            }
            outputBuffer_.append(s, n);
        }
    };
    appendRaw("HTTP/1.1 ", 9);
    char numBuf[32];
    auto rc = std::to_chars(numBuf, numBuf + sizeof(numBuf), code);
    appendRaw(numBuf, static_cast<size_t>(rc.ptr - numBuf));
    appendRaw(" ", 1);
    const char* rsn = reason(code);
    appendRaw(rsn, std::strlen(rsn));
    appendRaw("\r\n", 2);
    if (!contentType.empty()) {
        appendRaw("Content-Type: ", 14);
        appendRaw(contentType.data(), contentType.size());
        appendRaw("\r\n", 2);
    }
    if (code != 304) {
        appendRaw("Content-Length: ", 16);
        auto lc = std::to_chars(numBuf, numBuf + sizeof(numBuf), body.size());
        appendRaw(numBuf, static_cast<size_t>(lc.ptr - numBuf));
        appendRaw("\r\n", 2);
    }
    if (!extraHeaders.empty()) {
        appendRaw(extraHeaders.data(), extraHeaders.size());
    }
    if (keepAlive_) {
        static constexpr char kTailKA[] = "Connection: keep-alive\r\nServer: HighPerfWebServer/3.0 LanShare\r\n\r\n";
        appendRaw(kTailKA, sizeof(kTailKA) - 1);
    } else {
        static constexpr char kTailClose[] = "Connection: close\r\nServer: HighPerfWebServer/3.0 LanShare\r\n\r\n";
        appendRaw(kTailClose, sizeof(kTailClose) - 1);
    }
    if (p != hbuf) {
        outputBuffer_.append(hbuf, static_cast<size_t>(p - hbuf));
    }
    if (!headOnly_ && code != 304 && !body.empty()) {
        outputBuffer_.append(body.data(), body.size());
    }
    state_ = State::kResponding;
    touchActivity();
    if (metrics_) {
        metrics_->onResponse();
        if (code >= 400 && code < 500) metrics_->onClientError();
        if (code >= 500) metrics_->onServerError();
    }
    logAccess(code, body.size());
}

void HttpConnection::respondError(int code, const std::string& message) {
    respondJson(code, "{\"error\":\"" + http::jsonEscape(message) + "\"}\n");
}

void HttpConnection::logAccess(int statusCode, uint64_t bytes) {
    if (logger_ && logger_->accessEnabled()) {          // 访问日志默认关闭：关闭时连字符串都不拼
        logger_->access(request_.method() + " " + request_.target() + " -> " + std::to_string(statusCode) +
                        " bytes=" + std::to_string(bytes));
    }
}

std::string HttpConnection::detectMimeType(const std::string& path) {
    const auto dotPos = path.find_last_of('.');
    if (dotPos == std::string::npos) return "application/octet-stream";
    const std::string ext = http::toLower(path.substr(dotPos));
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

// ======================= 写 =======================

void HttpConnection::handleWrite(Epoll& ep, int64_t nowMsVal) {
    cachedNowMs_ = nowMsVal;
    int saveErrno = 0;
    while (true) {
        while (zcHdrLen_ > 0 || zcBodyLen_ > 0) {
            ssize_t len = 0;
            if (zcHdrLen_ > 0 && zcBodyLen_ > 0) {
                struct iovec iov[2];
                iov[0].iov_base = const_cast<char*>(zcHdrPtr_);
                iov[0].iov_len = zcHdrLen_;
                iov[1].iov_base = const_cast<char*>(zcBodyPtr_);
                iov[1].iov_len = zcBodyLen_;
                len = ::writev(socket_.getFd(), iov, 2);
            } else if (zcHdrLen_ > 0) {
                len = ::write(socket_.getFd(), zcHdrPtr_, zcHdrLen_);
            } else {
                len = ::write(socket_.getFd(), zcBodyPtr_, zcBodyLen_);
            }
            if (len > 0) {
                if (metrics_) metrics_->addBytesWritten(static_cast<size_t>(len));
                touchActivity();
                size_t rem = static_cast<size_t>(len);
                if (zcHdrLen_ > 0) {
                    const size_t take = std::min(rem, zcHdrLen_);
                    zcHdrPtr_ += take;
                    zcHdrLen_ -= take;
                    rem -= take;
                }
                if (rem > 0 && zcBodyLen_ > 0) {
                    const size_t take = std::min(rem, zcBodyLen_);
                    zcBodyPtr_ += take;
                    zcBodyLen_ -= take;
                }
                continue;
            }
            if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                // Spill any unpinned zero-copy remainder into outputBuffer_ so slow clients are 100% UAF-free
                if (!zcPin_) {
                    if (zcHdrLen_ > 0) {
                        outputBuffer_.append(zcHdrPtr_, zcHdrLen_);
                        zcHdrPtr_ = nullptr;
                        zcHdrLen_ = 0;
                    }
                    if (zcBodyLen_ > 0) {
                        outputBuffer_.append(zcBodyPtr_, zcBodyLen_);
                        zcBodyPtr_ = nullptr;
                        zcBodyLen_ = 0;
                    }
                }
                if (!writeEventArmed_) {
                    ep.modFd(socket_.getFd(), EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP);
                    writeEventArmed_ = true;
                }
                return;
            }
            if (len < 0 && errno == EINTR) continue;
            closeConnection();
            return;
        }
        zcPin_.reset();
        while (outputBuffer_.readableBytes() > 0) {
            const ssize_t len = outputBuffer_.writeFd(socket_.getFd(), &saveErrno);
            if (len > 0) {
                if (metrics_) metrics_->addBytesWritten(static_cast<size_t>(len));
                touchActivity();
                continue;
            }
            if (saveErrno == EAGAIN || saveErrno == EWOULDBLOCK) {
                if (!writeEventArmed_) {
                    ep.modFd(socket_.getFd(), EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP);
                    writeEventArmed_ = true;
                }
                return;
            }
            if (saveErrno == EINTR) continue;
            closeConnection();
            return;
        }
        while (fileFd_ != -1 && fileOffset_ < fileEnd_) {
            const size_t want = static_cast<size_t>(std::min<off_t>(fileEnd_ - fileOffset_, 1 << 20));
            const ssize_t sent = ::sendfile(socket_.getFd(), fileFd_, &fileOffset_, want);
            if (sent > 0) {
                if (metrics_) metrics_->addBytesWritten(static_cast<size_t>(sent));
                touchActivity();
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {   // 发送缓冲区满了：背压，等 EPOLLOUT
                if (!writeEventArmed_) {
                    ep.modFd(socket_.getFd(), EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP);
                    writeEventArmed_ = true;
                }
                return;
            }
            if (sent < 0 && errno == EINTR) continue;
            closeConnection();                     // 文件被截短（sent==0）或其他错误
            return;
        }
        if (fileFd_ != -1) {
            ::close(fileFd_);
            fileFd_ = -1;
        }
        // 一个响应发完了
        if (!keepAlive_) {
            closeConnection();
            return;
        }
        request_.init();
        state_ = State::kReadHeader;
        headOnly_ = false;
        process();                                 // pipeline：Buffer 里可能已经有下一个请求
        if (isClosed()) return;
        if (state_ == State::kResponding) continue;
        if (peerShutdown_) {
            closeConnection();
            return;
        }
        if (writeEventArmed_) {
            ep.modFd(socket_.getFd(), EPOLLIN | EPOLLET | EPOLLRDHUP);
            writeEventArmed_ = false;
        }
        return;
    }
}
