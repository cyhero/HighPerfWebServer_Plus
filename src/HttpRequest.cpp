#include "HttpRequest.h"
#include "Buffer.h"
#include "HttpUtil.h"
#include <algorithm>
#include <cctype>
#include <cstring>

void HttpRequest::init() {
    headerDone_ = false;
    method_.clear();
    target_.clear();
    path_.clear();
    version_.clear();
    headers_.clear();
    query_.clear();
    contentLength_ = 0;
    contentLengthValid_ = true;
}

HttpRequest::ParseResult HttpRequest::parse(Buffer& buff, size_t maxHeaderBytes) {
    if (headerDone_) return ParseResult::kOk;
    const char* begin = buff.peek();
    const char* end = begin + buff.readableBytes();
    static const char kEnd[] = "\r\n\r\n";
    const char* headerEnd = std::search(begin, end, kEnd, kEnd + 4);
    if (headerEnd == end) {
        // 还没收全：如果已经超过上限，就不用再等了（防止慢速发送超大请求头把内存吃光）
        return buff.readableBytes() > maxHeaderBytes ? ParseResult::kTooLarge : ParseResult::kNeedMore;
    }
    if (static_cast<size_t>(headerEnd - begin) + 4 > maxHeaderBytes) {
        return ParseResult::kTooLarge;
    }
    // 允许请求之间夹杂空行（RFC 7230 3.5：服务器应忽略请求行之前的空行）
    while (begin + 1 < headerEnd && begin[0] == '\r' && begin[1] == '\n') begin += 2;

    const std::string block(begin, headerEnd);
    buff.retrieveUntil(headerEnd + 4);

    size_t pos = 0;
    bool first = true;
    while (pos <= block.size()) {
        size_t eol = block.find("\r\n", pos);
        if (eol == std::string::npos) eol = block.size();
        const std::string line = block.substr(pos, eol - pos);
        if (first) {
            if (!parseRequestLine_(line)) return ParseResult::kBad;
            first = false;
        } else if (!line.empty()) {
            if (!parseHeaderLine_(line)) return ParseResult::kBad;
        }
        pos = eol + 2;
    }
    if (first) return ParseResult::kBad;

    auto it = headers_.find("content-length");
    if (it != headers_.end()) {
        const std::string& v = it->second;
        contentLengthValid_ = !v.empty() && v.size() <= 19 &&
                              std::all_of(v.begin(), v.end(), [](unsigned char c) { return std::isdigit(c); });
        contentLength_ = contentLengthValid_ ? std::stoull(v) : 0;
    }
    headerDone_ = true;
    return ParseResult::kOk;
}

bool HttpRequest::parseRequestLine_(const std::string& line) {
    const size_t sp1 = line.find(' ');
    if (sp1 == std::string::npos || sp1 == 0) return false;
    const size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos || sp2 == sp1 + 1) return false;
    method_ = line.substr(0, sp1);
    target_ = line.substr(sp1 + 1, sp2 - sp1 - 1);
    version_ = line.substr(sp2 + 1);
    if (version_ != "HTTP/1.1" && version_ != "HTTP/1.0") return false;
    if (target_.empty() || target_[0] != '/') return false;

    std::string rawPath = target_;
    const size_t hash = rawPath.find('#');
    if (hash != std::string::npos) rawPath.resize(hash);
    const size_t q = rawPath.find('?');
    if (q != std::string::npos) {
        query_ = http::parseQuery(rawPath.substr(q + 1));
        rawPath.resize(q);
    }
    path_ = http::urlDecode(rawPath);
    if (path_.find('\0') != std::string::npos) return false;   // %00 截断攻击
    return true;
}

bool HttpRequest::parseHeaderLine_(const std::string& line) {
    const size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) return false;
    std::string key = http::toLower(line.substr(0, colon));
    size_t vs = colon + 1;
    while (vs < line.size() && (line[vs] == ' ' || line[vs] == '\t')) ++vs;
    size_t ve = line.size();
    while (ve > vs && (line[ve - 1] == ' ' || line[ve - 1] == '\t')) --ve;
    headers_[key] = line.substr(vs, ve - vs);
    return true;
}

std::string HttpRequest::query(const std::string& key) const {
    auto it = query_.find(key);
    return it == query_.end() ? std::string() : it->second;
}

std::string HttpRequest::header(const std::string& lowerKey) const {
    auto it = headers_.find(lowerKey);
    return it == headers_.end() ? std::string() : it->second;
}

bool HttpRequest::isChunked() const {
    return http::toLower(header("transfer-encoding")).find("chunked") != std::string::npos;
}

bool HttpRequest::isKeepAlive() const {
    const std::string conn = http::toLower(header("connection"));
    if (version_ == "HTTP/1.1") return conn.find("close") == std::string::npos;     // 1.1 默认长连接
    return conn.find("keep-alive") != std::string::npos;                              // 1.0 默认短连接
}
