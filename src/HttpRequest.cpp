#include "HttpRequest.h"
#include "Buffer.h"
#include "HttpUtil.h"
#include <algorithm>
#include <cctype>
#include <cstring>

namespace {

inline bool iequalsAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca == cb) continue;
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return true;
}

inline bool icontainsAscii(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        if (iequalsAscii(hay.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

inline std::string_view trimOws(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

}  // namespace

void HttpRequest::init() {
    headerDone_ = false;
    isHttp11_ = false;
    isChunked_ = false;
    isKeepAlive_ = false;
    hasConnectionHeader_ = false;
    method_.clear();
    target_.clear();
    path_.clear();
    version_.clear();
    headerCount_ = 0;
    if (!query_.empty()) query_.clear();
    contentLength_ = 0;
    contentLengthValid_ = true;
}

HttpRequest::ParseResult HttpRequest::parse(Buffer& buff, size_t maxHeaderBytes) {
    if (headerDone_) return ParseResult::kOk;
    const char* begin = buff.peek();
    const size_t readable = buff.readableBytes();
    if (readable < 4) {
        return readable > maxHeaderBytes ? ParseResult::kTooLarge : ParseResult::kNeedMore;
    }
    const char* headerEnd = static_cast<const char*>(::memmem(begin, readable, "\r\n\r\n", 4));
    if (!headerEnd) {
        return readable > maxHeaderBytes ? ParseResult::kTooLarge : ParseResult::kNeedMore;
    }
    const size_t headerTotalLen = static_cast<size_t>(headerEnd - begin) + 4;
    if (headerTotalLen > maxHeaderBytes) {
        return ParseResult::kTooLarge;
    }

    // RFC 7230 3.5: ignore leading empty lines before request line
    const char* cur = begin;
    while (cur + 1 < headerEnd && cur[0] == '\r' && cur[1] == '\n') cur += 2;

    bool first = true;
    while (cur <= headerEnd) {
        const char* eol = static_cast<const char*>(::memmem(cur, static_cast<size_t>(headerEnd - cur), "\r\n", 2));
        const char* lineEnd = eol ? eol : headerEnd;
        const std::string_view line(cur, static_cast<size_t>(lineEnd - cur));
        if (first) {
            if (!parseRequestLine_(line)) {
                buff.retrieve(headerTotalLen);
                return ParseResult::kBad;
            }
            first = false;
        } else if (!line.empty()) {
            if (!parseHeaderLine_(line)) {
                buff.retrieve(headerTotalLen);
                return ParseResult::kBad;
            }
        }
        if (!eol) break;
        cur = eol + 2;
    }

    buff.retrieve(headerTotalLen);
    if (first) return ParseResult::kBad;

    if (!hasConnectionHeader_) {
        isKeepAlive_ = isHttp11_;
    }

    headerDone_ = true;
    return ParseResult::kOk;
}

bool HttpRequest::parseRequestLine_(std::string_view line) {
    const size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) return false;
    const size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 == sp1 + 1) return false;

    const std::string_view ver = line.substr(sp2 + 1);
    if (ver == "HTTP/1.1") {
        isHttp11_ = true;
    } else if (ver == "HTTP/1.0") {
        isHttp11_ = false;
    } else {
        return false;
    }

    const std::string_view tgt = line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (tgt.empty() || tgt[0] != '/') return false;

    method_.assign(line.data(), sp1);
    target_.assign(tgt.data(), tgt.size());
    version_.assign(ver.data(), ver.size());

    std::string_view rawPath = tgt;
    const size_t hash = rawPath.find('#');
    if (hash != std::string_view::npos) rawPath = rawPath.substr(0, hash);
    const size_t q = rawPath.find('?');
    if (q != std::string_view::npos) {
        query_ = http::parseQuery(std::string(rawPath.substr(q + 1)));
        rawPath = rawPath.substr(0, q);
    }

    if (rawPath.find('%') == std::string_view::npos) {
        path_.assign(rawPath.data(), rawPath.size());
    } else {
        path_ = http::urlDecode(std::string(rawPath));
    }
    if (path_.find('\0') != std::string::npos) return false;
    return true;
}

bool HttpRequest::parseHeaderLine_(std::string_view line) {
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) return false;
    const std::string_view rawKey = line.substr(0, colon);
    const std::string_view val = trimOws(line.substr(colon + 1));

    // Fast-path hot headers without lowercasing copies first
    if (iequalsAscii(rawKey, "connection")) {
        hasConnectionHeader_ = true;
        if (iequalsAscii(val, "close")) {
            isKeepAlive_ = false;
        } else if (iequalsAscii(val, "keep-alive")) {
            isKeepAlive_ = true;
        } else {
            isKeepAlive_ = isHttp11_ && !icontainsAscii(val, "close");
        }
    } else if (iequalsAscii(rawKey, "content-length")) {
        if (val.empty() || val.size() > 19) {
            contentLengthValid_ = false;
            contentLength_ = 0;
        } else {
            uint64_t parsed = 0;
            bool ok = true;
            for (char c : val) {
                if (c < '0' || c > '9') { ok = false; break; }
                parsed = parsed * 10 + static_cast<uint64_t>(c - '0');
            }
            contentLengthValid_ = ok;
            contentLength_ = ok ? parsed : 0;
        }
    } else if (iequalsAscii(rawKey, "transfer-encoding")) {
        if (icontainsAscii(val, "chunked")) {
            isChunked_ = true;
        }
    }

    // Store lowercased key for general header() / hasHeader() lookups (only non-Host or all)
    // Skip storing "host" and "user-agent" and "accept" only? No, keep full API fidelity by storing all,
    // reusing vector capacity across requests.
    // Reuse existing header string slots to eliminate per-request heap allocations
    for (size_t i = 0; i < headerCount_; ++i) {
        auto& kv = headers_[i];
        if (kv.first.size() == rawKey.size() && iequalsAscii(kv.first, rawKey)) {
            kv.second.assign(val.data(), val.size());
            return true;
        }
    }
    if (headerCount_ == headers_.size()) {
        headers_.emplace_back();
    }
    auto& slot = headers_[headerCount_++];
    slot.first.resize(rawKey.size());
    for (size_t i = 0; i < rawKey.size(); ++i) {
        slot.first[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(rawKey[i])));
    }
    slot.second.assign(val.data(), val.size());
    return true;
}

std::string HttpRequest::query(const std::string& key) const {
    auto it = query_.find(key);
    return it == query_.end() ? std::string() : it->second;
}

std::string HttpRequest::header(const std::string& lowerKey) const {
    for (size_t i = 0; i < headerCount_; ++i) {
        if (headers_[i].first == lowerKey) return headers_[i].second;
    }
    return std::string();
}

bool HttpRequest::hasHeader(const std::string& lowerKey) const {
    for (size_t i = 0; i < headerCount_; ++i) {
        if (headers_[i].first == lowerKey) return true;
    }
    return false;
}
