#include "Buffer.h"
#include "HttpRequest.h"
#include "HttpUtil.h"
#include "ServerMetrics.h"
#include "StaticFileCache.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

static void testBuffer() {
    Buffer buf(16);
    assert(buf.readableBytes() == 0);
    buf.append("hello ", 6);
    buf.append("world", 5);
    assert(buf.readableBytes() == 11);
    assert(std::string(buf.peek(), 5) == "hello");
    buf.retrieve(6);
    assert(buf.readableBytes() == 5);
    // Trigger internal compaction (makeSpace_ without resize)
    buf.append("0123456789", 10);
    assert(buf.readableBytes() == 15);
    assert(buf.retrieveAllAsString() == "world0123456789");
    assert(buf.readableBytes() == 0);
    // Growth beyond initial capacity
    std::string big(4096, 'A');
    buf.append(big);
    assert(buf.readableBytes() == 4096);
    buf.retrieveAll();
    assert(buf.readableBytes() == 0);
    std::cout << "  PASS testBuffer\n";
}

static void testHttpRequest() {
    {
        Buffer b;
        b.append("GET /api/info?foo=bar&name=%E4%B8%AD%E6%96%87 HTTP/1.1\r\n"
                 "Host: 127.0.0.1:8888\r\n"
                 "Connection: keep-alive\r\n"
                 "X-Token: secret123\r\n\r\n");
        HttpRequest req;
        assert(req.parse(b, 16384) == HttpRequest::ParseResult::kOk);
        assert(req.method() == "GET");
        assert(req.path() == "/api/info");
        assert(req.version() == "HTTP/1.1");
        assert(req.isKeepAlive());
        assert(req.query("foo") == "bar");
        assert(req.query("name") == "中文");
        assert(req.header("x-token") == "secret123");
        assert(b.readableBytes() == 0);
    }
    {
        // Partial header -> kNeedMore, then complete -> kOk
        Buffer b;
        b.append("GET /healthz HTTP/1.1\r\nHost: x\r\n");
        HttpRequest req;
        assert(req.parse(b, 16384) == HttpRequest::ParseResult::kNeedMore);
        b.append("\r\n");
        assert(req.parse(b, 16384) == HttpRequest::ParseResult::kOk);
        assert(req.path() == "/healthz");
    }
    {
        // Null byte injection -> kBad
        Buffer b;
        b.append("GET /foo%00bar HTTP/1.1\r\nHost: x\r\n\r\n");
        HttpRequest req;
        assert(req.parse(b, 16384) == HttpRequest::ParseResult::kBad);
    }
    {
        // Header too large -> kTooLarge
        Buffer b;
        b.append("GET / HTTP/1.1\r\nX-Big: " + std::string(1024, 'x') + "\r\n\r\n");
        HttpRequest req;
        assert(req.parse(b, 256) == HttpRequest::ParseResult::kTooLarge);
    }
    {
        // Content-Length parsing & invalid Content-Length
        Buffer b;
        b.append("POST /api/upload HTTP/1.1\r\nContent-Length: 12345\r\n\r\n");
        HttpRequest req;
        assert(req.parse(b, 16384) == HttpRequest::ParseResult::kOk);
        assert(req.contentLengthValid());
        assert(req.contentLength() == 12345);
    }
    {
        Buffer b;
        b.append("POST /api/upload HTTP/1.1\r\nContent-Length: -5\r\n\r\n");
        HttpRequest req;
        assert(req.parse(b, 16384) == HttpRequest::ParseResult::kOk);
        assert(!req.contentLengthValid());
    }
    {
        // HTTP/1.0 default close, keep-alive explicit
        Buffer b;
        b.append("GET /healthz HTTP/1.0\r\nHost: x\r\n\r\n");
        HttpRequest req;
        assert(req.parse(b, 16384) == HttpRequest::ParseResult::kOk);
        assert(!req.isKeepAlive());
    }
    std::cout << "  PASS testHttpRequest\n";
}

static void testHttpUtil() {
    assert(http::sanitizeFilename("../../etc/passwd") == "passwd");
    assert(http::sanitizeFilename("...hidden") == "hidden");
    assert(http::urlDecode("hello%20world+1", true) == "hello world 1");
    assert(http::urlDecode("hello%20world+1", false) == "hello world+1");
    assert(http::jsonEscape("a\"b\nc") == "a\\\"b\\nc");
    std::cout << "  PASS testHttpUtil\n";
}

static void testServerMetricsConcurrent() {
    ServerMetrics m;
    constexpr int kThreads = 8;
    constexpr int kIters = 100000;
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&m]() {
            for (int i = 0; i < kIters; ++i) {
                m.onRequest();
                m.onResponse();
                m.addBytesRead(10);
                m.addBytesWritten(20);
            }
        });
    }
    for (auto& th : ts) th.join();
    const std::string j = m.toJson();
    assert(j.find("\"total_requests\":800000") != std::string::npos);
    assert(j.find("\"total_responses\":800000") != std::string::npos);
    assert(j.find("\"bytes_read\":8000000") != std::string::npos);
    assert(j.find("\"bytes_written\":16000000") != std::string::npos);
    std::cout << "  PASS testServerMetricsConcurrent\n";
}

static void testStaticFileCache() {
    StaticFileCache cache("./resources");
    auto e1 = cache.get("/index.html", "text/html; charset=utf-8");
    assert(e1 != nullptr);
    assert(!e1->content.empty());
    assert(!e1->etag.empty());
    auto e2 = cache.get("/index.html", "text/html; charset=utf-8");
    assert(e2 == e1);
    auto missing = cache.get("/does_not_exist_12345.html", "text/plain");
    assert(missing == nullptr);
    std::cout << "  PASS testStaticFileCache\n";
}

int main() {
    std::cout << "== Running core C++ unit tests ==\n";
    testBuffer();
    testHttpRequest();
    testHttpUtil();
    testServerMetricsConcurrent();
    testStaticFileCache();
    std::cout << "ALL CORE TESTS PASSED\n";
    return 0;
}
