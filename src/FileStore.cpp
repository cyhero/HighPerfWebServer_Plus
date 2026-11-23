#include "FileStore.h"
#include "HttpUtil.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <random>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace {
const char* kTmpPrefix = ".upload-";
bool isTempName(const std::string& n) { return n.rfind(kTmpPrefix, 0) == 0; }
}

FileStore::FileStore(std::string dir) : dir_(std::move(dir)) {
    while (dir_.size() > 1 && dir_.back() == '/') dir_.pop_back();
    ::mkdir(dir_.c_str(), 0755);
    struct stat st {};
    ok_ = ::stat(dir_.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && ::access(dir_.c_str(), W_OK) == 0;
    if (ok_) {                                   // 清理上次异常退出留下的临时文件
        if (DIR* d = ::opendir(dir_.c_str())) {
            while (dirent* e = ::readdir(d)) {
                if (isTempName(e->d_name)) ::unlink((dir_ + "/" + e->d_name).c_str());
            }
            ::closedir(d);
        }
    }
}

std::string FileStore::pathOf(const std::string& name) const {
    if (name.empty() || name != http::sanitizeFilename(name) || isTempName(name)) return {};
    return dir_ + "/" + name;
}

bool FileStore::stat(const std::string& name, Info& out) const {
    const std::string p = pathOf(name);
    struct stat st {};
    if (p.empty() || ::stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    out.name = name;
    out.size = static_cast<uint64_t>(st.st_size);
    out.mtime = st.st_mtime;
    out.mtimeNs = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    return true;
}

std::vector<FileStore::Info> FileStore::list() const {
    std::vector<Info> out;
    DIR* d = ::opendir(dir_.c_str());
    if (!d) return out;
    while (dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n == "." || n == ".." || isTempName(n)) continue;
        Info info;
        if (stat(n, info)) out.push_back(std::move(info));
    }
    ::closedir(d);
    std::sort(out.begin(), out.end(), [](const Info& a, const Info& b) {
        return a.mtimeNs != b.mtimeNs ? a.mtimeNs > b.mtimeNs : a.name < b.name;
    });
    return out;
}

bool FileStore::remove(const std::string& name) {
    const std::string p = pathOf(name);
    return !p.empty() && ::unlink(p.c_str()) == 0;
}

int FileStore::createTemp(std::string& tmpPath) {
    static std::atomic<uint64_t> seq{0};
    std::random_device rd;
    for (int attempt = 0; attempt < 8; ++attempt) {
        tmpPath = dir_ + "/" + kTmpPrefix + std::to_string(::getpid()) + "-" +
                  std::to_string(seq.fetch_add(1)) + "-" + std::to_string(rd());
        const int fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) return fd;
        if (errno != EEXIST) break;
    }
    tmpPath.clear();
    return -1;
}

bool FileStore::commit(const std::string& tmpPath, const std::string& desiredName, std::string& finalName) {
    std::string base = desiredName, ext;
    const size_t dot = desiredName.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        base = desiredName.substr(0, dot);
        ext = desiredName.substr(dot);
    }
    // link() 在目标已存在时失败（EEXIST），天然防止两个并发上传互相覆盖；成功后再删掉临时名
    for (int i = 0; i < 1000; ++i) {
        const std::string candidate = i == 0 ? desiredName : base + " (" + std::to_string(i) + ")" + ext;
        const std::string target = pathOf(candidate);
        if (target.empty()) return false;
        if (::link(tmpPath.c_str(), target.c_str()) == 0) {
            ::unlink(tmpPath.c_str());
            finalName = candidate;
            return true;
        }
        if (errno != EEXIST) return false;
    }
    return false;
}

void FileStore::abort(const std::string& tmpPath) {
    if (!tmpPath.empty()) ::unlink(tmpPath.c_str());
}

uint64_t FileStore::freeBytes() const {
    struct statvfs vfs {};
    if (::statvfs(dir_.c_str(), &vfs) != 0) return 0;
    return static_cast<uint64_t>(vfs.f_bavail) * vfs.f_frsize;
}
