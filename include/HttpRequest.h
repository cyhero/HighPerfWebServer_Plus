#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

class Buffer;

class HttpRequest {
public:
    enum class ParseResult {
        kNeedMore,
        kOk,
        kBad,
        kTooLarge,
    };

    HttpRequest() {
        headers_.reserve(16);
        init();
    }
    void init();

    ParseResult parse(Buffer& buff, size_t maxHeaderBytes);
    bool headerDone() const { return headerDone_; }

    const std::string& method() const { return method_; }
    const std::string& target() const { return target_; }
    const std::string& path() const { return path_; }
    const std::string& version() const { return version_; }
    std::string query(const std::string& key) const;
    std::string header(const std::string& lowerKey) const;
    bool hasHeader(const std::string& lowerKey) const;

    uint64_t contentLength() const { return contentLength_; }
    bool contentLengthValid() const { return contentLengthValid_; }
    bool isChunked() const { return isChunked_; }
    bool isKeepAlive() const { return isKeepAlive_; }

private:
    bool parseRequestLine_(std::string_view line);
    bool parseHeaderLine_(std::string_view line);

    bool headerDone_;
    bool isHttp11_;
    bool isChunked_;
    bool isKeepAlive_;
    bool hasConnectionHeader_;
    std::string method_;
    std::string target_;
    std::string path_;
    std::string version_;
    std::vector<std::pair<std::string, std::string>> headers_;
    size_t headerCount_ = 0;
    std::unordered_map<std::string, std::string> query_;
    uint64_t contentLength_;
    bool contentLengthValid_;
};
