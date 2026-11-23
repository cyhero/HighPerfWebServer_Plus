#pragma once
// 共享文件目录（上传的文件存这里）。所有方法线程安全：多个 SubReactor 线程会同时调用。
// 上传流程：createTemp() 拿到 .part 临时文件 → 边收边写 → commit() 原子地改成正式名字；
// 中途断开就 abort() 删掉临时文件，目录里永远看不到半截文件。
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

class FileStore {
public:
    struct Info {
        std::string name;
        uint64_t size = 0;
        time_t mtime = 0;
        int64_t mtimeNs = 0;
    };

    explicit FileStore(std::string dir);
    const std::string& dir() const { return dir_; }
    bool ok() const { return ok_; }

    std::vector<Info> list() const;                         // 按修改时间倒序
    bool stat(const std::string& name, Info& out) const;    // name 必须是 sanitize 过的单段文件名
    std::string pathOf(const std::string& name) const;      // 非法名字返回空串
    bool remove(const std::string& name);

    int createTemp(std::string& tmpPath);                   // 返回 fd，失败 -1
    bool commit(const std::string& tmpPath, const std::string& desiredName, std::string& finalName);
    void abort(const std::string& tmpPath);
    uint64_t freeBytes() const;

private:
    std::string dir_;
    bool ok_ = false;
};
