#include "kernel/log/lock.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <string>

namespace thinking::kernel {

WriteLock::~WriteLock() {
    if (m_fd >= 0) {
        static_cast<void>(::flock(m_fd, LOCK_UN));
        ::close(m_fd);
    }
}

std::expected<std::unique_ptr<WriteLock>, Error> WriteLock::acquire(std::string_view sessionDir) {
    const std::filesystem::path dir(sessionDir);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return std::unexpected(Error{"not_found", "session directory not found"});
    }
    const std::string lockPath = (dir / "write.lock").string();
    const int fd = ::open(lockPath.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        return std::unexpected(
            Error{"io_error", std::string("open write.lock: ") + std::strerror(errno)});
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int err = errno;
        ::close(fd);
        if (err == EWOULDBLOCK || err == EAGAIN) {
            return std::unexpected(Error{"session_busy", "session already open for writing"});
        }
        return std::unexpected(Error{"io_error", std::string("flock: ") + std::strerror(err)});
    }
    return std::make_unique<WriteLock>(fd);
}

}  // namespace thinking::kernel
