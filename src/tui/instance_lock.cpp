#include "instance_lock.h"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace thinking::tui {

namespace {

std::string trimLine(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' ||
                             text.back() == '\t')) {
        text.pop_back();
    }
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.erase(text.begin());
    }
    return text;
}

std::string lockBusyMessage(const std::string &path, const std::string &existing) {
    std::string message = "another Thinking TUI is using this sessions root (" + path + ")";
    if (!existing.empty()) {
        message += ": " + trimLine(existing);
    }
    message += "; close it or choose a different --sessions-root";
    return message;
}

std::int64_t nowMs() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

}  // namespace

InstanceLock::InstanceLock(std::string path) : m_path(std::move(path)) {}

InstanceLock::~InstanceLock() { release(); }

InstanceLock::InstanceLock(InstanceLock &&other) noexcept : m_path(std::move(other.m_path)) {
#if defined(_WIN32)
    m_handle = std::exchange(other.m_handle, nullptr);
#else
    m_fd = std::exchange(other.m_fd, -1);
#endif
}

InstanceLock &InstanceLock::operator=(InstanceLock &&other) noexcept {
    if (this == &other) return *this;
    release();
    m_path = std::move(other.m_path);
#if defined(_WIN32)
    m_handle = std::exchange(other.m_handle, nullptr);
#else
    m_fd = std::exchange(other.m_fd, -1);
#endif
    return *this;
}

void InstanceLock::release() {
#if defined(_WIN32)
    if (m_handle != nullptr) {
        OVERLAPPED overlapped{};
        UnlockFileEx(static_cast<HANDLE>(m_handle), 0, 1, 0, &overlapped);
        CloseHandle(static_cast<HANDLE>(m_handle));
        m_handle = nullptr;
    }
#else
    if (m_fd >= 0) {
        (void)::flock(m_fd, LOCK_UN);
        (void)::close(m_fd);
        m_fd = -1;
    }
#endif
}

std::expected<InstanceLock, std::string> InstanceLock::acquire(const std::string &sessionsRoot) {
    std::error_code ec;
    std::filesystem::create_directories(sessionsRoot, ec);
    if (ec) {
        return std::unexpected("cannot create sessions root " + sessionsRoot + ": " + ec.message());
    }
    const std::string path = (std::filesystem::path(sessionsRoot) / ".thinking-tui.lock").string();
#if defined(_WIN32)
    const std::int64_t pid = static_cast<std::int64_t>(GetCurrentProcessId());
#else
    const std::int64_t pid = static_cast<std::int64_t>(getpid());
#endif
    const std::string payload =
        "{\"pid\":" + std::to_string(pid) + ",\"startedAt\":" + std::to_string(nowMs()) + "}\n";
#if defined(_WIN32)
    HANDLE handle =
        CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::unexpected("cannot open TUI lock file " + path + ": error " +
                               std::to_string(static_cast<unsigned long>(GetLastError())));
    }
    OVERLAPPED overlapped{};
    if (LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                   &overlapped) == 0) {
        std::string existing;
        char buffer[256] = {};
        DWORD read = 0;
        SetFilePointer(handle, 0, nullptr, FILE_BEGIN);
        if (ReadFile(handle, buffer, sizeof(buffer) - 1, &read, nullptr) != 0 && read > 0) {
            existing.assign(buffer, read);
        }
        CloseHandle(handle);
        return std::unexpected(lockBusyMessage(path, existing));
    }
    SetFilePointer(handle, 0, nullptr, FILE_BEGIN);
    SetEndOfFile(handle);
    DWORD written = 0;
    (void)WriteFile(handle, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
    InstanceLock lock(path);
    lock.m_handle = handle;
    return lock;
#else
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        return std::unexpected("cannot open TUI lock file " + path + ": " +
                               std::string(std::strerror(errno)));
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        std::string existing;
        (void)::lseek(fd, 0, SEEK_SET);
        char buffer[256] = {};
        const ssize_t count = ::read(fd, buffer, sizeof(buffer) - 1);
        if (count > 0) existing.assign(buffer, static_cast<std::size_t>(count));
        (void)::close(fd);
        return std::unexpected(lockBusyMessage(path, existing));
    }
    (void)::ftruncate(fd, 0);
    (void)::lseek(fd, 0, SEEK_SET);
    const ssize_t written = ::write(fd, payload.data(), payload.size());
    if (written < 0) {
        (void)::flock(fd, LOCK_UN);
        (void)::close(fd);
        return std::unexpected("cannot write TUI lock file " + path + ": " +
                               std::string(std::strerror(errno)));
    }
    InstanceLock lock(path);
    lock.m_fd = fd;
    return lock;
#endif
}

}  // namespace thinking::tui
