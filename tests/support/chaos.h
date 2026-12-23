#pragma once

#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <functional>

namespace thinking::test {

struct ChaosChildResult {
    bool exited = false;
    int exitCode = -1;
    bool signaled = false;
    int signal = 0;
};

inline ChaosChildResult runInChild(const std::function<void()> &fn) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        fn();
        ::_exit(0);
    }
    ChaosChildResult result;
    if (pid < 0) return result;
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) return result;
    if (WIFEXITED(status)) {
        result.exited = true;
        result.exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.signaled = true;
        result.signal = WTERMSIG(status);
    }
    return result;
}

inline void setChaosPoint(const char *point) { ::setenv("THINKING_CHAOS_KILL_AT", point, 1); }

}  // namespace thinking::test
