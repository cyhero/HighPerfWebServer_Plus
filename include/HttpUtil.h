#pragma once
// HTTP 相关的小工具：URL 编解码、文件名清洗、转义、HTTP 日期。全部是无状态的纯函数，便于单独测试。
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <string>
#include <unordered_map>

namespace http {

inline int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 百分号解码。plusAsSpace 只在解析查询串时打开（表单编码里 + 表示空格，路径里不是）。
// 非法的 %XX 原样保留，不会抛异常。
inline std::string urlDecode(const std::string& in, bool plusAsSpace = false) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (c == '%' && i + 2 < in.size()) {
            const int hi = hexValue(in[i + 1]);
            const int lo = hexValue(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(plusAsSpace && c == '+' ? ' ' : c);
    }
    return out;
}

inline std::string urlEncode(const std::string& in) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
    }
    return out;
}

// 解析 a=1&b=%E4%B8%AD 这样的查询串
inline std::unordered_map<std::string, std::string> parseQuery(const std::string& query) {
    std::unordered_map<std::string, std::string> result;
    size_t start = 0;
    while (start <= query.size()) {
        size_t amp = query.find('&', start);
        if (amp == std::string::npos) amp = query.size();
        const std::string pair = query.substr(start, amp - start);
        if (!pair.empty()) {
            const size_t eq = pair.find('=');
            if (eq == std::string::npos) {
                result[urlDecode(pair, true)] = "";
            } else {
                result[urlDecode(pair.substr(0, eq), true)] = urlDecode(pair.substr(eq + 1), true);
            }
        }
        start = amp + 1;
    }
    return result;
}

// 用户上传的文件名只保留"最后一段"，去掉路径分隔符和控制字符，挡住 ../ 和绝对路径。
// 返回空串表示这个名字不能用。
inline std::string sanitizeFilename(const std::string& raw) {
    std::string name = raw;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string out;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f) continue;                 // 控制字符
        if (c == '"' || c == '<' || c == '>' || c == '|' || c == ':' || c == '*' || c == '?') {
            out.push_back('_');                               // Windows 不允许的字符，统一换成 _
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());  // 不允许隐藏文件、. 和 ..
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    if (out.size() > 200) out = out.substr(out.size() - 200);  // 文件名长度上限（字节）
    return out;
}

inline std::string htmlEscape(const std::string& in) {
    std::string out;
    for (char c : in) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

inline std::string jsonEscape(const std::string& in) {
    std::string out;
    for (unsigned char c : in) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

// RFC 7231 的 HTTP 日期：Sun, 06 Nov 1994 08:49:37 GMT
inline std::string httpDate(time_t t) {
    char buf[64];
    struct tm tmv;
    gmtime_r(&t, &tmv);
    std::strftime(buf, sizeof buf, "%a, %d %b %Y %H:%M:%S GMT", &tmv);
    return buf;
}

inline std::string toLower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace http
