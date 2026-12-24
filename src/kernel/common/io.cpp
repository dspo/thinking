#include "kernel/common/io.h"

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
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

namespace thinking::kernel {

namespace {

Error errnoError(std::string_view what, int err) {
    return Error{"io_error", std::string(what) + ": " + std::strerror(err)};
}

}  // namespace

std::expected<void, Error> writeAll(int fd, std::string_view data) {
    std::size_t written = 0;
    while (written < data.size()) {
#if defined(_WIN32)
        const unsigned int chunk = static_cast<unsigned int>(
            data.size() - written > 1U << 30U ? 1U << 30U : data.size() - written);
        const int n = ::_write(fd, data.data() + written, chunk);
#else
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(errnoError("write", errno));
        }
        if (n == 0) return std::unexpected(Error{"io_error", "write returned 0"});
        written += static_cast<std::size_t>(n);
    }
    return {};
}

std::expected<void, Error> fsyncFd(int fd) {
    while (true) {
#if defined(_WIN32)
        const int rc = ::_commit(fd);
#else
        const int rc = ::fsync(fd);
#endif
        if (rc == 0) break;
        if (errno == EINTR) continue;
        return std::unexpected(errnoError("fsync", errno));
    }
    return {};
}

std::expected<void, Error> fsyncDir(std::string_view dirPath) {
#if defined(_WIN32)
    (void)dirPath;
    return {};
#else
    const std::string path(dirPath);
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return std::unexpected(errnoError("open dir", errno));
    const auto result = fsyncFd(fd);
    ::close(fd);
    return result;
#endif
}

std::expected<void, Error> truncateFile(std::string_view path, std::uint64_t size) {
    const std::string p(path);
#if defined(_WIN32)
    const int fd = ::_open(p.c_str(), _O_WRONLY | _O_BINARY);
    if (fd < 0) return std::unexpected(errnoError("open truncate", errno));
    const int truncResult = ::_chsize_s(fd, static_cast<__int64>(size));
    const int savedErr = errno;
    const auto syncResult =
        truncResult == 0 ? fsyncFd(fd) : std::unexpected(errnoError("ftruncate", savedErr));
    ::_close(fd);
    if (truncResult != 0) return syncResult;
    return syncResult;
#else
    const int fd = ::open(p.c_str(), O_WRONLY);
    if (fd < 0) return std::unexpected(errnoError("open truncate", errno));
    const int truncResult = ::ftruncate(fd, static_cast<off_t>(size));
    const int savedErr = errno;
    const auto syncResult =
        truncResult == 0 ? fsyncFd(fd) : std::unexpected(errnoError("ftruncate", savedErr));
    ::close(fd);
    if (truncResult != 0) return syncResult;
    return syncResult;
#endif
}

std::expected<std::uint64_t, Error> fileSize(std::string_view path) {
    const std::string p(path);
#if defined(_WIN32)
    struct _stat64 st{};
    if (::_stat64(p.c_str(), &st) != 0) return std::unexpected(errnoError("stat", errno));
    return static_cast<std::uint64_t>(st.st_size);
#else
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return std::unexpected(errnoError("stat", errno));
    return static_cast<std::uint64_t>(st.st_size);
#endif
}

std::expected<void, Error> writeAtomicFile(std::string_view path, std::string_view content) {
    const std::filesystem::path target(path);
    const std::filesystem::path parent = target.parent_path();
    std::error_code ec;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) return std::unexpected(Error{"io_error", "create_directories: " + ec.message()});
    }
#if defined(_WIN32)
    static std::atomic<unsigned long> counter{0};
    const unsigned long unique =
        (static_cast<unsigned long>(::_getpid()) << 16U) ^ counter.fetch_add(1);
    const std::filesystem::path tempPath =
        (parent.empty() ? std::filesystem::path(".") : parent) /
        (target.filename().string() + ".tmp-" + std::to_string(unique));
    const std::string temp = tempPath.string();
    const int fd =
        ::_open(temp.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) return std::unexpected(errnoError("open temp", errno));
    const auto writeResult = writeAll(fd, content);
    const auto syncResult = writeResult ? fsyncFd(fd) : writeResult;
    const int closeResult = ::_close(fd);
    if (!writeResult || !syncResult) {
        (void)::DeleteFileA(temp.c_str());
        return !writeResult ? writeResult : syncResult;
    }
    if (closeResult != 0) {
        const int err = errno;
        (void)::DeleteFileA(temp.c_str());
        return std::unexpected(errnoError("close", err));
    }
    if (::MoveFileExA(temp.c_str(), target.string().c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        const int err = static_cast<int>(::GetLastError());
        (void)::DeleteFileA(temp.c_str());
        return std::unexpected(Error{"io_error", "rename: error " + std::to_string(err)});
    }
    return {};
#else
    const std::string tmpl = (parent.empty() ? std::string(".") : parent.string()) + "/." +
                             target.filename().string() + ".tmp-XXXXXX";
    std::string mutableTmpl = tmpl;
    const int fd = ::mkstemp(mutableTmpl.data());
    if (fd < 0) return std::unexpected(errnoError("mkstemp", errno));
    const auto writeResult = writeAll(fd, content);
    if (!writeResult) {
        ::close(fd);
        ::unlink(mutableTmpl.c_str());
        return writeResult;
    }
    const auto syncResult = fsyncFd(fd);
    const int closeResult = ::close(fd);
    if (!syncResult) {
        ::unlink(mutableTmpl.c_str());
        return syncResult;
    }
    if (closeResult != 0) {
        ::unlink(mutableTmpl.c_str());
        return std::unexpected(errnoError("close", errno));
    }
    if (::rename(mutableTmpl.c_str(), target.c_str()) != 0) {
        const int err = errno;
        ::unlink(mutableTmpl.c_str());
        return std::unexpected(errnoError("rename", err));
    }
    if (!parent.empty()) {
        const auto dirSync = fsyncDir(parent.string());
        if (!dirSync) return dirSync;
    }
    return {};
#endif
}

std::expected<std::string, Error> readWholeFile(std::string_view path) {
    std::ifstream file(std::string(path), std::ios::binary | std::ios::ate);
    if (!file)
        return std::unexpected(Error{"io_error", std::string("cannot read ") + std::string(path)});
    const std::streampos end = file.tellg();
    if (end < 0) {
        return std::unexpected(Error{"io_error", std::string("read failed ") + std::string(path)});
    }
    const auto size = static_cast<std::size_t>(end);
    file.seekg(0, std::ios::beg);
    std::string content(size, '\0');
    if (size > 0) {
        file.read(content.data(), static_cast<std::streamsize>(size));
    }
    if (!file) {
        return std::unexpected(Error{"io_error", std::string("read failed ") + std::string(path)});
    }
    return content;
}

std::expected<std::vector<std::uint8_t>, Error> readWholeFileBytes(std::string_view path) {
    auto text = readWholeFile(path);
    if (!text) return std::unexpected(text.error());
    return std::vector<std::uint8_t>(text->begin(), text->end());
}

}  // namespace thinking::kernel
