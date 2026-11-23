#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct ServerConfig {
    std::string host = "0.0.0.0";
    uint16_t port = 8888;
    size_t threadCount = 8;
    std::string resourceRoot = "./resources";
    std::string accessLogPath;
    std::string errorLogPath = "./error.log";
    int idleTimeoutMs = 15000;
    std::string configFilePath;
    // ---- 局域网文件快传 ----
    std::string storageDir = "./shared";      // 上传的文件存放目录
    uint64_t maxUploadBytes = 4ULL << 30;     // 单个文件上限，默认 4GB
    std::string token;                         // 访问口令；为空表示不需要口令（只建议在可信局域网里这样用）
    size_t maxHeaderBytes = 16 * 1024;         // 请求头上限，超过回 431
};
