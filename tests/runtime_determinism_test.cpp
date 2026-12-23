#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <string>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "runtime/js/pool.h"

using thinking::kernel::Json;
using thinking::runtime::js::JsPool;
using thinking::runtime::js::JsStepCallbacks;
using thinking::runtime::js::JsStepRequest;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string runDeterministicStep() {
    JsPool pool;
    JsStepRequest request;
    request.taskId = "t-9-0";
    request.sessionId = "det-session";
    request.phase = "run";
    request.nowMs = 1700000000000LL;
    request.script =
        "const a = Math.floor(ctx.random() * 1000000);"
        "const b = Math.floor(Math.random() * 1000000);"
        "await ctx.sleep(25);"
        "const e1 = await ctx.effect('fs.read', {path: 'a'});"
        "const e2 = await ctx.effect('fs.write', {path: 'b', content: 'x'}, {class: 'idempotent'});"
        "return {kind:'done', result:{a, b, now: ctx.now(), e1, e2}};";
    JsStepCallbacks callbacks;
    callbacks.effect = [](const std::string &kind, const Json &, const std::string &cls) {
        return thinking::kernel::objectOf(
            {{"ok", Json(true)},
             {"value", thinking::kernel::objectOf({{"kind", Json(kind)}, {"cls", Json(cls)}})}});
    };
    auto result = pool.runStep(request, callbacks);
    if (!result) return "ERROR:" + result.error().code + ":" + result.error().message;
    return thinking::kernel::canonical(result->outcome);
}

static std::string childOutput(const std::filesystem::path &file) {
    const pid_t pid = ::fork();
    check(pid >= 0, "determinism.fork");
    if (pid == 0) {
        const std::string output = runDeterministicStep();
        auto written = thinking::kernel::writeAtomicFile(file.string(), output);
        ::_exit(written ? 0 : 1);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return "CHILD_FAILED";
    }
    auto content = thinking::kernel::readWholeFile(file.string());
    return content ? *content : "READ_FAILED";
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-determinism-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string first = childOutput(base / "one.txt");
    const std::string second = childOutput(base / "two.txt");
    const std::string parent = runDeterministicStep();
    check(first.starts_with("{") && first == second,
          "determinism.two_processes_identical_step_output");
    check(first == parent, "determinism.parent_matches_children");
    check(first.contains("1700000000025"), "determinism.virtual_time_in_result");
    check(first.contains("\"cls\":\"idempotent\"") && first.contains("\"cls\":\"pure\""),
          "determinism.effect_classes_in_call_sequence");
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
