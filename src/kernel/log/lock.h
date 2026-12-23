#pragma once

#include <memory>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/log/format.h"

namespace thinking::kernel {

// 可写打开的进程锁：<sessionDir>/write.lock 上的排他 flock。只读打开不触碰。
class WriteLock {
public:
    explicit WriteLock(int fd) : m_fd(fd) {}
    ~WriteLock();
    WriteLock(const WriteLock &) = delete;
    WriteLock &operator=(const WriteLock &) = delete;
    WriteLock(WriteLock &&) = delete;
    WriteLock &operator=(WriteLock &&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<WriteLock>, Error> acquire(
        std::string_view sessionDir);

private:
    int m_fd = -1;
};

}  // namespace thinking::kernel
