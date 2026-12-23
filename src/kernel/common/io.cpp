#include "kernel/common/io.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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
        const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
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
    while (::fsync(fd) != 0) {
        if (errno == EINTR) continue;
        return std::unexpected(errnoError("fsync", errno));
    }
    return {};
}

std::expected<void, Error> fsyncDir(std::string_view dirPath) {
    const std::string path(dirPath);
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return std::unexpected(errnoError("open dir", errno));
    const auto result = fsyncFd(fd);
    ::close(fd);
    return result;
}

std::expected<void, Error> truncateFile(std::string_view path, std::uint64_t size) {
    const std::string p(path);
    const int fd = ::open(p.c_str(), O_WRONLY);
    if (fd < 0) return std::unexpected(errnoError("open truncate", errno));
    const int truncResult = ::ftruncate(fd, static_cast<off_t>(size));
    const int savedErr = errno;
    const auto syncResult =
        truncResult == 0 ? fsyncFd(fd) : std::unexpected(errnoError("ftruncate", savedErr));
    ::close(fd);
    if (truncResult != 0) return syncResult;
    return syncResult;
}

std::expected<std::uint64_t, Error> fileSize(std::string_view path) {
    const std::string p(path);
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return std::unexpected(errnoError("stat", errno));
    return static_cast<std::uint64_t>(st.st_size);
}

std::expected<void, Error> writeAtomicFile(std::string_view path, std::string_view content) {
    const std::filesystem::path target(path);
    const std::filesystem::path parent = target.parent_path();
    std::error_code ec;
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) return std::unexpected(Error{"io_error", "create_directories: " + ec.message()});
    }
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
}

std::expected<std::string, Error> readWholeFile(std::string_view path) {
    std::ifstream file(std::string(path), std::ios::binary);
    if (!file)
        return std::unexpected(Error{"io_error", std::string("cannot read ") + std::string(path)});
    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!file.eof() && file.fail()) {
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
