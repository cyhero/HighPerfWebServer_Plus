#pragma once
// HTTP/1.1 请求头解析器。
// 设计：等到整个请求头（以 \r\n\r\n 结尾）都到齐了再一次性解析，避免逐行状态机在头部被拆包时的各种边界；
// 请求体不在这里读——由 HttpConnection 按 Content-Length 流式处理（上传大文件时不能整个放进内存）。
#include <cstdint>
#include <string>
#include <unordered_map>

class Buffer;

class HttpRequest {
public:
    enum class ParseResult {
        kNeedMore,   // 请求头还没收全
        kOk,         // 请求头解析完成，已从 Buffer 里取走
        kBad,        // 格式错误 -> 400
        kTooLarge,   // 请求头超过上限 -> 431
    };

    HttpRequest() { init(); }
    void init();

    ParseResult parse(Buffer& buff, size_t maxHeaderBytes);
    bool headerDone() const { return headerDone_; }

    const std::string& method() const { return method_; }
    const std::string& target() const { return target_; }      // 原始请求目标（含查询串，未解码）
    const std::string& path() const { return path_; }          // 已解码的路径，不含查询串
    const std::string& version() const { return version_; }
    std::string query(const std::string& key) const;            // 查询参数（已解码），没有返回空串
    std::string header(const std::string& lowerKey) const;      // 头部名不区分大小写，传小写
    bool hasHeader(const std::string& lowerKey) const { return headers_.count(lowerKey) > 0; }

    // Content-Length：没有该头返回 0；值非法时 contentLengthValid() 为 false
    uint64_t contentLength() const { return contentLength_; }
    bool contentLengthValid() const { return contentLengthValid_; }
    bool isChunked() const;
    bool isKeepAlive() const;

private:
    bool parseRequestLine_(const std::string& line);
    bool parseHeaderLine_(const std::string& line);

    bool headerDone_;
    std::string method_;
    std::string target_;
    std::string path_;
    std::string version_;
    std::unordered_map<std::string, std::string> headers_;
    std::unordered_map<std::string, std::string> query_;
    uint64_t contentLength_;
    bool contentLengthValid_;
};
