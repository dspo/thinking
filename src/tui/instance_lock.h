#pragma once

#include <expected>
#include <string>

namespace thinking::tui {

// 单实例锁定同一 sessionsRoot：持久锁文件记录 PID，进程崩溃后由 OS 自动释放锁，
// 不做陈旧锁 unlink（避免 TOCTOU）。POSIX 用 flock，Windows 用 LockFileEx。
class InstanceLock {
public:
    static std::expected<InstanceLock, std::string> acquire(const std::string &sessionsRoot);

    InstanceLock(const InstanceLock &) = delete;
    InstanceLock &operator=(const InstanceLock &) = delete;
    InstanceLock(InstanceLock &&other) noexcept;
    InstanceLock &operator=(InstanceLock &&other) noexcept;
    ~InstanceLock();

private:
    explicit InstanceLock(std::string path);
    void release();

    std::string m_path;
#if defined(_WIN32)
    void *m_handle = nullptr;
#else
    int m_fd = -1;
#endif
};

}  // namespace thinking::tui
