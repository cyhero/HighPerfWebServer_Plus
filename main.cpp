#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

#include "Epoll.h"
#include "InetAddress.h"
#include "ServerConfig.h"
#include "ServerConfigLoader.h"
#include "ServerLogger.h"
#include "ServerMetrics.h"
#include "Socket.h"
#include "StaticFileCache.h"
#include "SubReactor.h"
#include "FileStore.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>

namespace {
std::atomic<bool> gRunning{true};

void handleSignal(int) {
    gRunning.store(false);
}

void printUsage(const char* program) {
    std::cout << "Usage: " << program
              << " [--host IP] [--port PORT] [--threads N] [--resources PATH]"
              << " [--access-log PATH] [--error-log PATH] [--idle-timeout-ms N]"
              << " [--storage DIR] [--max-upload-mb N] [--token TOKEN]"
              << " [--config PATH]\n";
}

bool loadConfigFromArgs(int argc, char* argv[], ServerConfig& config) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            std::string errorMessage;
            if (!ServerConfigLoader::loadFromFile(argv[++i], config, errorMessage)) {
                std::cerr << errorMessage << '\n';
                return false;
            }
        }
    }
    return true;
}

bool parseArgs(int argc, char* argv[], ServerConfig& config) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            config.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            config.port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--threads" && i + 1 < argc) {
            config.threadCount = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (arg == "--resources" && i + 1 < argc) {
            config.resourceRoot = argv[++i];
        } else if (arg == "--access-log" && i + 1 < argc) {
            config.accessLogPath = argv[++i];
        } else if (arg == "--error-log" && i + 1 < argc) {
            config.errorLogPath = argv[++i];
        } else if (arg == "--idle-timeout-ms" && i + 1 < argc) {
            config.idleTimeoutMs = std::stoi(argv[++i]);
        } else if (arg == "--storage" && i + 1 < argc) {
            config.storageDir = argv[++i];
        } else if (arg == "--max-upload-mb" && i + 1 < argc) {
            config.maxUploadBytes = static_cast<uint64_t>(std::stoull(argv[++i])) << 20;
        } else if (arg == "--token" && i + 1 < argc) {
            config.token = argv[++i];
        } else if (arg == "--config" && i + 1 < argc) {
            ++i;
        } else if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return false;
        } else {
            std::cerr << "Unknown argument: " << arg << '\n';
            printUsage(argv[0]);
            return false;
        }
    }
    return true;
}

// 列出本机的 IPv4 地址（跳过回环），用来打印"手机上打开 http://192.168.x.x:8888"
std::vector<std::string> lanAddresses() {
    std::vector<std::string> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* p = list; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        const std::string ifname = p->ifa_name ? p->ifa_name : "";
        if (ifname.rfind("docker", 0) == 0 || ifname.rfind("br-", 0) == 0 || ifname.rfind("veth", 0) == 0) continue;  // 容器虚拟网卡，手机连不上
        char buf[INET_ADDRSTRLEN];
        const auto* sin = reinterpret_cast<sockaddr_in*>(p->ifa_addr);
        if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf)) continue;
        if (std::string(buf).rfind("127.", 0) == 0) continue;
        out.emplace_back(buf);
    }
    freeifaddrs(list);
    return out;
}

std::string normalizePath(const std::string& path) {
    namespace fs = std::filesystem;
    if (path.empty()) {
        return path;
    }
    const fs::path fsPath(path);
    if (fsPath.is_absolute()) {
        return fsPath.lexically_normal().string();
    }
    return fs::absolute(fsPath).lexically_normal().string();
}
}

int main(int argc, char* argv[]) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handleSignal);
    signal(SIGTERM, handleSignal);

    ServerConfig config;
    if (!loadConfigFromArgs(argc, argv, config)) {
        return 1;
    }
    if (!parseArgs(argc, argv, config)) {
        return 0;
    }
    config.resourceRoot = normalizePath(config.resourceRoot);
    config.accessLogPath = normalizePath(config.accessLogPath);
    config.errorLogPath = normalizePath(config.errorLogPath);
    config.storageDir = normalizePath(config.storageDir);

    auto metrics = std::make_shared<ServerMetrics>();
    auto logger = std::make_shared<ServerLogger>(config.accessLogPath, config.errorLogPath);
    auto fileCache = std::make_shared<StaticFileCache>(config.resourceRoot);
    auto fileStore = std::make_shared<FileStore>(config.storageDir);
    if (!fileStore->ok()) {
        std::cerr << "storage dir not writable: " << config.storageDir << '\n';
        return 1;
    }
    if (config.threadCount == 0) {
        config.threadCount = 1;
    }

    InetAddress serverAddress(config.host.c_str(), config.port);
    fileCache->warmup("/index.html", "text/html; charset=utf-8");

    std::vector<std::unique_ptr<SubReactor>> subReactors;
    subReactors.reserve(config.threadCount);
    bool useReusePort = (config.port > 0);
    for (size_t i = 0; i < config.threadCount; ++i) {
        auto reactor = std::make_unique<SubReactor>(i, config, metrics, logger, fileCache, fileStore);
        if (useReusePort && !reactor->enableReusePortAcceptor(serverAddress)) {
            useReusePort = false;
        }
        subReactors.push_back(std::move(reactor));
    }

    if (useReusePort) {
        for (auto& reactor : subReactors) {
            reactor->start();
        }

        logger->info("HighPerfWebServer_Plus listening on " + config.host + ":" + std::to_string(config.port) +
                     " with SO_REUSEPORT multi-acceptor model and " + std::to_string(config.threadCount) +
                     " sub reactors");
        logger->info("static root=" + config.resourceRoot +
                     " access_log=" + config.accessLogPath +
                     " error_log=" + config.errorLogPath +
                     " idle_timeout_ms=" + std::to_string(config.idleTimeoutMs));
        logger->info("storage=" + config.storageDir +
                     " max_upload_mb=" + std::to_string(config.maxUploadBytes >> 20) +
                     " token=" + (config.token.empty() ? "<none>" : "<set>"));

        std::cout << "LAN Share is running. Open one of these on your phone or another computer:\n";
        const auto addrs = lanAddresses();
        if (addrs.empty()) {
            std::cout << "  http://127.0.0.1:" << config.port << "/\n";
        } else {
            for (const auto& ip : addrs) {
                std::cout << "  http://" << ip << ":" << config.port << "/\n";
            }
        }
        if (config.token.empty()) {
            std::cout << "  (no token set: anyone on this network can upload/download; use --token to protect it)\n";
        }
        std::cout.flush();

        while (gRunning.load()) {
            usleep(50000);
        }
    } else {
        // Fallback: single main acceptor + round-robin dispatch
        subReactors.clear();
        Socket serverSocket;
        serverSocket.bind(serverAddress);
        serverSocket.listen();
        serverSocket.setNonBlocking();

        Epoll acceptorEpoll;
        acceptorEpoll.addFd(serverSocket.getFd(), EPOLLIN | EPOLLET);

        for (size_t i = 0; i < config.threadCount; ++i) {
            auto reactor = std::make_unique<SubReactor>(i, config, metrics, logger, fileCache, fileStore);
            reactor->start();
            subReactors.push_back(std::move(reactor));
        }

        logger->info("HighPerfWebServer_Plus listening on " + config.host + ":" + std::to_string(config.port) +
                     " with main-sub reactor model and " + std::to_string(config.threadCount) +
                     " sub reactors");
        logger->info("static root=" + config.resourceRoot +
                     " access_log=" + config.accessLogPath +
                     " error_log=" + config.errorLogPath +
                     " idle_timeout_ms=" + std::to_string(config.idleTimeoutMs));
        logger->info("storage=" + config.storageDir +
                     " max_upload_mb=" + std::to_string(config.maxUploadBytes >> 20) +
                     " token=" + (config.token.empty() ? "<none>" : "<set>"));

        size_t nextReactorIndex = 0;
        std::vector<epoll_event> activeEvents;
        while (gRunning.load()) {
            acceptorEpoll.poll(activeEvents, 500);
            for (const auto& event : activeEvents) {
                if (event.data.fd != serverSocket.getFd()) {
                    continue;
                }
                while (true) {
                    InetAddress clientAddress;
                    const int clientFd = serverSocket.acceptNonBlocking(clientAddress);
                    if (clientFd == -1) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        }
                        logger->warn("accept failed: " + std::string(std::strerror(errno)));
                        break;
                    }
                    metrics->onAccept();
                    auto& target = subReactors[nextReactorIndex % subReactors.size()];
                    target->enqueueConnection(clientFd);
                    ++nextReactorIndex;
                }
            }
        }
    }

    logger->info("server shutting down");
    for (auto& reactor : subReactors) {
        reactor->stop();
    }
    return 0;
}
