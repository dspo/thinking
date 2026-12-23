// JSONL IO 原语实现：跨进程追加、整文件原子替换、读取与存在性（POSIX/Windows 分支）。
#include "runtime/textfile/jsonl.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace thinking::jsonl {

namespace {

class FdGuard {
public:
    explicit FdGuard(int fd) : fd_(fd) {}
    ~FdGuard() {
#if defined(_WIN32)
        if (fd_ >= 0) ::_close(fd_);
#else
        if (fd_ >= 0) ::close(fd_);
#endif
    }
    FdGuard(const FdGuard &) = delete;
    FdGuard &operator=(const FdGuard &) = delete;
    [[nodiscard]] int get() const { return fd_; }

private:
    int fd_;
};

[[nodiscard]] bool WriteAll(int fd, std::span<const char> data) {
    size_t off = 0;
    while (off < data.size()) {
#if defined(_WIN32)
        const unsigned int chunk = static_cast<unsigned int>(
            data.size() - off > (1U << 30U) ? (1U << 30U) : data.size() - off);
        const int n = ::_write(fd, data.data() + off, chunk);
#else
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

[[nodiscard]] bool SyncFd(int fd) {
    while (true) {
#if defined(_WIN32)
        const int rc = ::_commit(fd);
#else
        const int rc = ::fsync(fd);
#endif
        if (rc == 0) return true;
        if (errno == EINTR) continue;
        return false;
    }
}

std::string ErrorText(std::string_view what, const std::string &path, int err) {
#if defined(_WIN32)
    return std::format("{} {}: {}", what, path, std::system_category().message(err));
#else
    return std::format("{} {}: {}", what, path, std::strerror(err));
#endif
}

}  // namespace

std::expected<void, std::string> Append(const std::string &path, std::string_view line) {
#if defined(_WIN32)
    const int fd =
        ::_open(path.c_str(), _O_CREAT | _O_WRONLY | _O_APPEND | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    const int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0644);
#endif
    if (fd < 0) {
        return std::unexpected(ErrorText("open", path, errno));
    }
    FdGuard guard(fd);
#if !defined(_WIN32)
    if (::flock(guard.get(), LOCK_EX) != 0) {
        return std::unexpected(ErrorText("flock", path, errno));
    }
#endif
    std::string buf;
    buf.reserve(line.size() + 1);
    buf.append(line);
    buf.push_back('\n');
    if (!WriteAll(guard.get(), buf)) {
        return std::unexpected(ErrorText("write", path, errno));
    }
    if (!SyncFd(guard.get())) {
        return std::unexpected(ErrorText("sync", path, errno));
    }
    return {};
}

std::expected<std::vector<std::string>, std::string> Read(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) return std::vector<std::string>{};
        const int e = errno;
        return std::unexpected(ErrorText("open", path, e));
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    if (f.bad()) return std::unexpected(std::format("read {} failed", path));
    return lines;
}

std::expected<void, std::string> WriteAtomic(const std::string &path,
                                             std::span<const char> content) {
    namespace fs = std::filesystem;
    const fs::path target{path};
    const std::string dir =
        target.has_parent_path() ? target.parent_path().string() : std::string(".");
    std::error_code ec;
    if (!target.has_parent_path() || dir.empty() || dir == ".") {
        // 当前目录无需创建。
    } else {
        fs::create_directories(target.parent_path(), ec);
        if (ec) return std::unexpected(std::format("create_directories {}: {}", dir, ec.message()));
    }
#if defined(_WIN32)
    static std::atomic<unsigned long> counter{0};
    const unsigned long unique =
        (static_cast<unsigned long>(::_getpid()) << 16U) ^ counter.fetch_add(1);
    const std::string tmp = (fs::path(dir) / ("jsonl-" + std::to_string(unique) + ".tmp")).string();
    const int fd =
        ::_open(tmp.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) return std::unexpected(ErrorText("open temp", tmp, errno));
    FdGuard guard(fd);
    if (!WriteAll(guard.get(), content)) {
        const int e = errno;
        (void)::DeleteFileA(tmp.c_str());
        return std::unexpected(ErrorText("write", tmp, e));
    }
    if (!SyncFd(guard.get())) {
        const int e = errno;
        (void)::DeleteFileA(tmp.c_str());
        return std::unexpected(ErrorText("sync", tmp, e));
    }
    if (::_close(guard.get()) != 0) {
        const int e = errno;
        (void)::DeleteFileA(tmp.c_str());
        return std::unexpected(ErrorText("close", tmp, e));
    }
    if (::MoveFileExA(tmp.c_str(), path.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        const int e = static_cast<int>(::GetLastError());
        (void)::DeleteFileA(tmp.c_str());
        return std::unexpected(ErrorText("rename", tmp, e));
    }
    return {};
#else
    std::string tmpl = (fs::path(dir) / "jsonl-XXXXXX").string();
    std::vector<char> name(tmpl.begin(), tmpl.end());
    name.push_back('\0');
    const int fd = ::mkstemp(name.data());
    if (fd < 0) return std::unexpected(ErrorText("mkstemp", dir, errno));
    FdGuard guard(fd);
    const std::string tmp(name.data());
    const auto fail = [&](std::string what) {
        const int e = errno;
        ::unlink(tmp.c_str());
        return std::unexpected(std::format("{}: {}", what, std::strerror(e)));
    };
    if (!WriteAll(guard.get(), content)) return fail(std::format("write {}", tmp));
    if (!SyncFd(guard.get())) return fail(std::format("sync {}", tmp));
    if (::rename(tmp.c_str(), path.c_str()) != 0)
        return fail(std::format("rename {} -> {}", tmp, path));
    return {};
#endif
}

bool Exists(const std::string &path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

}  // namespace thinking::jsonl
