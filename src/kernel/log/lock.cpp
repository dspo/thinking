#include "kernel/log/lock.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

namespace thinking::kernel {

WriteLock::~WriteLock() {
#if defined(_WIN32)
    if (m_fd >= 0) ::_close(m_fd);
#else
    if (m_fd >= 0) {
        static_cast<void>(::flock(m_fd, LOCK_UN));
        ::close(m_fd);
    }
#endif
}

std::expected<std::unique_ptr<WriteLock>, Error> WriteLock::acquire(std::string_view sessionDir) {
    const std::filesystem::path dir(sessionDir);
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return std::unexpected(Error{"not_found", "session directory not found"});
    }
    const std::string lockPath = (dir / "write.lock").string();
#if defined(_WIN32)
    int fd = -1;
    const errno_t rc = ::_sopen_s(&fd, lockPath.c_str(), _O_CREAT | _O_RDWR | _O_BINARY, _SH_DENYWR,
                                  _S_IREAD | _S_IWRITE);
    if (rc != 0 || fd < 0) {
        if (rc == EACCES || rc == EBUSY || rc == EAGAIN) {
            return std::unexpected(Error{"session_busy", "session already open for writing"});
        }
        return std::unexpected(
            Error{"io_error", "open write.lock failed: " + std::system_category().message(rc)});
    }
    return std::make_unique<WriteLock>(fd);
#else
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
#endif
}

}  // namespace thinking::kernel
