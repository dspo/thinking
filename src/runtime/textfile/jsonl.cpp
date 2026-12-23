// JSONL IO 原语实现：POSIX open/flock/write + mkstemp/fsync/rename。接口见 jsonl.h。
#include "runtime/textfile/jsonl.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <system_error>

namespace thinking::jsonl {

namespace {

// RAII fd：任意路径退出即 close，flock 随 fd 释放（杜绝泄漏/死锁）。
class FdGuard {
public:
    explicit FdGuard(int fd) : fd_(fd) {}
    ~FdGuard() {
        if (fd_ >= 0) ::close(fd_);
    }
    FdGuard(const FdGuard &) = delete;
    FdGuard &operator=(const FdGuard &) = delete;
    int get() const { return fd_; }

private:
    int fd_;
};

// 循环写满整缓冲（常规文件一般一次写完，循环仅兜 EINTR / 短写）。
[[nodiscard]] bool WriteAll(int fd, std::span<const char> data) {
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

}  // namespace

std::expected<void, std::string> Append(const std::string &path, std::string_view line) {
    const int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (fd < 0) {
        const int e = errno;
        return std::unexpected(std::format("open {}: {}", path, std::strerror(e)));
    }
    FdGuard guard(fd);
    if (::flock(guard.get(), LOCK_EX) != 0) {
        const int e = errno;
        return std::unexpected(std::format("flock {}: {}", path, std::strerror(e)));
    }
    // 行内容 + '\n' 拼成单缓冲一次 write（O_APPEND 下为原子追加，跨进程不撕裂）
    std::string buf;
    buf.reserve(line.size() + 1);
    buf.append(line);
    buf.push_back('\n');
    if (!WriteAll(guard.get(), buf)) {
        const int e = errno;
        return std::unexpected(std::format("write {}: {}", path, std::strerror(e)));
    }
    return {};  // close 释放 flock
}

std::expected<std::vector<std::string>, std::string> Read(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) return std::vector<std::string>{};  // 缺文件非错误
        const int e = errno;
        return std::unexpected(std::format("open {}: {}", path, std::strerror(e)));
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(f, line)) lines.push_back(line);  // getline 去行尾 '\n'，尾部换行不产空行
    if (f.bad()) return std::unexpected(std::format("read {} failed", path));
    return lines;
}

std::expected<void, std::string> WriteAtomic(const std::string &path,
                                             std::span<const char> content) {
    namespace fs = std::filesystem;
    const fs::path target{path};
    const std::string dir =
        target.has_parent_path() ? target.parent_path().string() : std::string(".");
    std::string tmpl = (fs::path(dir) / "jsonl-XXXXXX").string();
    std::vector<char> name(tmpl.begin(), tmpl.end());
    name.push_back('\0');  // mkstemp 就地改写 XXXXXX
    const int fd = ::mkstemp(name.data());
    if (fd < 0) {
        const int e = errno;
        return std::unexpected(std::format("mkstemp in {}: {}", dir, std::strerror(e)));
    }
    FdGuard guard(fd);
    const std::string tmp(name.data());
    // 失败即清临时文件；errno 先取再清理，防中间调用改写
    const auto fail = [&](std::string what) {
        const int e = errno;
        ::unlink(tmp.c_str());
        return std::unexpected(std::format("{}: {}", what, std::strerror(e)));
    };
    if (!WriteAll(guard.get(), content)) return fail(std::format("write {}", tmp));
    if (::fsync(guard.get()) != 0) return fail(std::format("fsync {}", tmp));
    if (::rename(tmp.c_str(), path.c_str()) != 0)
        return fail(std::format("rename {} -> {}", tmp, path));
    return {};
}

bool Exists(const std::string &path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

}  // namespace thinking::jsonl
