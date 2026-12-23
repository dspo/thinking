#include "runtime/effect/process_provider.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace thinking::runtime {

namespace {

constexpr std::size_t kMaxLines = 2000;
constexpr std::size_t kMaxBytes = static_cast<std::size_t>(128U) * 1024U;

std::vector<std::string_view> splitLines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t pos = text.find('\n', start);
        if (pos == std::string_view::npos) {
            if (start < text.size()) lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, pos - start));
        start = pos + 1;
    }
    return lines;
}

#if !defined(_WIN32)
void closeFd(int *fd) {
    if (*fd >= 0) {
        ::close(*fd);
        *fd = -1;
    }
}

void setNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void killGroup(pid_t pid) {
    if (pid > 0) {
        ::kill(-pid, SIGKILL);
        ::kill(pid, SIGKILL);
    }
}
#endif

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

std::string truncateProcessOutput(std::string_view text) {
    const auto lines = splitLines(text);
    if (lines.size() <= kMaxLines && text.size() <= kMaxBytes) return std::string(text);
    std::string out;
    if (lines.size() > kMaxLines) {
        const std::size_t head = kMaxLines / 2;
        const std::size_t tail = kMaxLines - head;
        for (std::size_t i = 0; i < head; ++i) {
            out.append(lines[i]);
            out.push_back('\n');
        }
        const std::size_t omitted = lines.size() - head - tail;
        out += "…[" + std::to_string(omitted) + " lines omitted]…\n";
        for (std::size_t i = lines.size() - tail; i < lines.size(); ++i) {
            out.append(lines[i]);
            if (i + 1 < lines.size() || text.ends_with('\n')) out.push_back('\n');
        }
    } else {
        out = std::string(text);
    }
    if (out.size() > kMaxBytes) {
        const std::size_t half = kMaxBytes / 2;
        const std::string marker = "\n…[bytes truncated]…\n";
        out = out.substr(0, half) + marker + out.substr(out.size() - half);
    }
    return out;
}

#if defined(_WIN32)
namespace {

std::wstring widenAscii(std::string_view text) { return std::wstring(text.begin(), text.end()); }

void appendWinProcessOutput(HANDLE pipe, std::string &buffer, bool &open,
                            const std::function<void(std::string_view, std::string_view)> &onChunk,
                            std::string_view stream) {
    if (!open) return;
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
        open = false;
        return;
    }
    while (available > 0) {
        char chunk[4096];
        DWORD read = 0;
        const DWORD want =
            available < sizeof(chunk) ? available : static_cast<DWORD>(sizeof(chunk));
        if (!ReadFile(pipe, chunk, want, &read, nullptr) || read == 0) break;
        buffer.append(chunk, read);
        if (onChunk) onChunk(stream, std::string_view(chunk, read));
        available -= read;
    }
}

void killWindowsTree(DWORD pid) {
    const std::string command = "taskkill /F /T /PID " + std::to_string(pid) + " >NUL 2>&1";
    (void)std::system(command.c_str());
}

std::expected<kernel::Json, kernel::Error> performWindowsProcess(
    const std::string &command, const std::string &cwd, std::int64_t timeoutMs,
    const std::vector<std::pair<std::string, std::string>> &envVars, const EffectContext &ctx,
    const ProcessChunkFn &onChunk) {
    std::string wrapped;
    for (const auto &[key, value] : envVars) {
        wrapped += "set \"" + key + "=" + value + "\" && ";
    }
    wrapped += command;
    const std::string commandLine = "cmd.exe /d /s /c \"" + wrapped + "\"";
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE outRead = nullptr;
    HANDLE outWrite = nullptr;
    HANDLE errRead = nullptr;
    HANDLE errWrite = nullptr;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0) || !CreatePipe(&errRead, &errWrite, &sa, 0)) {
        if (outRead != nullptr) CloseHandle(outRead);
        if (outWrite != nullptr) CloseHandle(outWrite);
        if (errRead != nullptr) CloseHandle(errRead);
        if (errWrite != nullptr) CloseHandle(errWrite);
        return std::unexpected(kernel::Error{"process_error", "pipe failed"});
    }
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdOutput = outWrite;
    startup.hStdError = errWrite;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION info{};
    std::wstring wideCommand = widenAscii(commandLine);
    std::wstring wideCwd = widenAscii(cwd);
    std::vector<wchar_t> mutableCommand(wideCommand.begin(), wideCommand.end());
    mutableCommand.push_back(L'\0');
    const BOOL created =
        CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                       nullptr, wideCwd.empty() ? nullptr : wideCwd.c_str(), &startup, &info);
    CloseHandle(outWrite);
    CloseHandle(errWrite);
    if (!created) {
        CloseHandle(outRead);
        CloseHandle(errRead);
        return std::unexpected(kernel::Error{"process_error", "CreateProcess failed"});
    }
    std::string stdoutText;
    std::string stderrText;
    bool outOpen = true;
    bool errOpen = true;
    const std::int64_t deadline = nowMs() + timeoutMs;
    bool timedOut = false;
    bool cancelled = false;
    while (outOpen || errOpen) {
        if (ctx.cancelled && ctx.cancelled()) {
            cancelled = true;
            killWindowsTree(info.dwProcessId);
            break;
        }
        if (nowMs() >= deadline) {
            timedOut = true;
            killWindowsTree(info.dwProcessId);
            break;
        }
        appendWinProcessOutput(outRead, stdoutText, outOpen, onChunk, "stdout");
        appendWinProcessOutput(errRead, stderrText, errOpen, onChunk, "stderr");
        if (WaitForSingleObject(info.hProcess, 0) == WAIT_OBJECT_0) {
            appendWinProcessOutput(outRead, stdoutText, outOpen, onChunk, "stdout");
            appendWinProcessOutput(errRead, stderrText, errOpen, onChunk, "stderr");
            if (!outOpen || !errOpen) {
                outOpen = false;
                errOpen = false;
            }
            break;
        }
        Sleep(10);
    }
    if (cancelled || timedOut) {
        WaitForSingleObject(info.hProcess, 2000);
    } else {
        WaitForSingleObject(info.hProcess, INFINITE);
    }
    DWORD exitCode = 0;
    if (!GetExitCodeProcess(info.hProcess, &exitCode)) exitCode = 1;
    CloseHandle(outRead);
    CloseHandle(errRead);
    CloseHandle(info.hThread);
    CloseHandle(info.hProcess);
    if (cancelled) return std::unexpected(kernel::Error{"aborted", "process cancelled"});
    kernel::Json::Object result{{"stdout", kernel::Json(truncateProcessOutput(stdoutText))},
                                {"stderr", kernel::Json(truncateProcessOutput(stderrText))},
                                {"exitCode", kernel::Json(static_cast<std::int64_t>(exitCode))}};
    if (timedOut) result.emplace("timedOut", kernel::Json(true));
    if (timedOut) result.emplace("killed", kernel::Json(true));
    return kernel::Json(std::move(result));
}

}  // namespace
#endif

ProcessProvider::ProcessProvider(ProcessChunkFn onChunk) : m_onChunk(std::move(onChunk)) {}

std::expected<kernel::Json, kernel::Error> ProcessProvider::perform(
    const std::string &kind, const kernel::Json &args, const EffectContext &ctx) const {
    if (kind != "process.exec") {
        return std::unexpected(kernel::Error{"unsupported_effect", "unknown process kind " + kind});
    }
    const kernel::Json *commandArg = args.find("command");
    if (!commandArg || !commandArg->isString() || commandArg->asString().empty()) {
        return std::unexpected(kernel::Error{"process_error", "command required"});
    }
    std::string cwd = ctx.cwd;
    if (const kernel::Json *cwdArg = args.find("cwd"); cwdArg && cwdArg->isString()) {
        cwd = cwdArg->asString();
    }
    std::int64_t timeoutMs = 120000;
    if (const kernel::Json *timeoutArg = args.find("timeoutMs");
        timeoutArg && timeoutArg->isInt() && timeoutArg->asInt() > 0) {
        timeoutMs = timeoutArg->asInt();
    }
    std::vector<std::pair<std::string, std::string>> envVars;
    if (const kernel::Json *env = args.find("env"); env && env->isObject()) {
        for (const auto &[key, value] : env->asObject()) {
            if (value.isString()) envVars.emplace_back(key, value.asString());
        }
    }

#if defined(_WIN32)
    return performWindowsProcess(commandArg->asString(), cwd, timeoutMs, envVars, ctx, m_onChunk);
#else
    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe(outPipe) != 0 || ::pipe(errPipe) != 0) {
        closeFd(&outPipe[0]);
        closeFd(&outPipe[1]);
        closeFd(&errPipe[0]);
        closeFd(&errPipe[1]);
        return std::unexpected(kernel::Error{"process_error", "pipe failed"});
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        closeFd(&outPipe[0]);
        closeFd(&outPipe[1]);
        closeFd(&errPipe[0]);
        closeFd(&errPipe[1]);
        return std::unexpected(kernel::Error{"process_error", "fork failed"});
    }
    if (pid == 0) {
        ::setsid();
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) ::_exit(126);
        for (const auto &[key, value] : envVars) ::setenv(key.c_str(), value.c_str(), 1);
        ::execl("/bin/sh", "sh", "-c", commandArg->asString().c_str(),
                static_cast<char *>(nullptr));
        ::_exit(127);
    }
    ::close(outPipe[1]);
    ::close(errPipe[1]);
    setNonBlocking(outPipe[0]);
    setNonBlocking(errPipe[0]);

    std::string stdoutText;
    std::string stderrText;
    const std::int64_t deadline = nowMs() + timeoutMs;
    bool timedOut = false;
    bool cancelled = false;
    int outFd = outPipe[0];
    int errFd = errPipe[0];
    bool statusReady = false;
    int waitStatus = 0;
    while (outFd >= 0 || errFd >= 0) {
        if (ctx.cancelled && ctx.cancelled()) {
            cancelled = true;
            killGroup(pid);
            break;
        }
        if (nowMs() >= deadline) {
            timedOut = true;
            killGroup(pid);
            break;
        }
        struct pollfd fds[2];
        int count = 0;
        int outIdx = -1;
        int errIdx = -1;
        if (outFd >= 0) {
            outIdx = count;
            fds[count++] = pollfd{outFd, POLLIN, 0};
        }
        if (errFd >= 0) {
            errIdx = count;
            fds[count++] = pollfd{errFd, POLLIN, 0};
        }
        const int ready = ::poll(fds, static_cast<nfds_t>(count), 20);
        if (ready > 0) {
            char buffer[4096];
            if (outIdx >= 0 && (fds[outIdx].revents & (POLLIN | POLLHUP)) != 0) {
                const ssize_t n = ::read(outFd, buffer, sizeof(buffer));
                if (n > 0) {
                    stdoutText.append(buffer, static_cast<std::size_t>(n));
                    if (m_onChunk)
                        m_onChunk("stdout", std::string_view(buffer, static_cast<std::size_t>(n)));
                } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                    closeFd(&outFd);
                }
            }
            if (errIdx >= 0 && (fds[errIdx].revents & (POLLIN | POLLHUP)) != 0) {
                const ssize_t n = ::read(errFd, buffer, sizeof(buffer));
                if (n > 0) {
                    stderrText.append(buffer, static_cast<std::size_t>(n));
                    if (m_onChunk)
                        m_onChunk("stderr", std::string_view(buffer, static_cast<std::size_t>(n)));
                } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                    closeFd(&errFd);
                }
            }
        }
    }
    closeFd(&outFd);
    closeFd(&errFd);
    if (cancelled || timedOut) {
        for (;;) {
            const pid_t waited = ::waitpid(pid, &waitStatus, 0);
            if (waited == pid || (waited < 0 && errno != EINTR)) break;
        }
    } else {
        for (;;) {
            const pid_t waited = ::waitpid(pid, &waitStatus, 0);
            if (waited == pid) {
                statusReady = true;
                break;
            }
            if (waited < 0 && errno != EINTR) break;
        }
    }
    if (cancelled) {
        return std::unexpected(kernel::Error{"aborted", "process cancelled"});
    }
    if (!statusReady) statusReady = true;
    int exitCode = -1;
    if (statusReady) {
        if (WIFEXITED(waitStatus))
            exitCode = WEXITSTATUS(waitStatus);
        else if (WIFSIGNALED(waitStatus))
            exitCode = 128 + WTERMSIG(waitStatus);
    }
    kernel::Json::Object result{{"stdout", kernel::Json(truncateProcessOutput(stdoutText))},
                                {"stderr", kernel::Json(truncateProcessOutput(stderrText))},
                                {"exitCode", kernel::Json(exitCode)}};
    if (timedOut) result.emplace("timedOut", kernel::Json(true));
    if (timedOut) result.emplace("killed", kernel::Json(true));
    return kernel::Json(std::move(result));
#endif
}

}  // namespace thinking::runtime
