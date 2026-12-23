#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/json.h"
#include "runtime/effect/process_provider.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::EffectContext;
using thinking::runtime::ProcessProvider;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

int main() {
    const auto dir = std::filesystem::temp_directory_path() / "thinking-process-test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string dirStr = std::filesystem::weakly_canonical(dir).string();
    EffectContext ctx;
    ctx.cwd = dirStr;

    std::vector<std::pair<std::string, std::string>> chunks;
    ProcessProvider provider([&chunks](std::string_view stream, std::string_view chunk) {
        chunks.emplace_back(std::string(stream), std::string(chunk));
    });
    auto basic = provider.perform(
        "process.exec", objectOf({{"command", Json("printf out; printf err >&2; exit 3")}}), ctx);
    check(basic.has_value(), "process.basic.ok");
    if (basic) {
        check(basic->find("stdout")->asString() == "out", "process.basic.stdout");
        check(basic->find("stderr")->asString() == "err", "process.basic.stderr");
        check(basic->find("exitCode")->asInt() == 3, "process.basic.exit_code");
        check(!basic->find("timedOut") && !basic->find("killed"), "process.basic.no_flags");
    }
    bool sawOut = false, sawErr = false;
    for (const auto &[stream, chunk] : chunks) {
        if (stream == "stdout" && chunk == "out") sawOut = true;
        if (stream == "stderr" && chunk == "err") sawErr = true;
    }
    check(sawOut && sawErr, "process.basic.stream_chunks");

    auto cwdEnv = provider.perform("process.exec",
                                   objectOf({{"command", Json("printf '%s|%s' \"$PWD\" \"$FOO\"")},
                                             {"env", objectOf({{"FOO", Json("bar")}})}}),
                                   ctx);
    check(cwdEnv.has_value() && cwdEnv->find("stdout")->asString() == dirStr + "|bar",
          "process.cwd_and_env");
    auto invalid = provider.perform("process.exec", Json::object(), ctx);
    check(!invalid.has_value() && invalid.error().code == "process_error",
          "process.missing_command");
    check(!provider.perform("process.unknown", Json::object(), ctx).has_value(),
          "process.unknown_kind");

    const std::string bigOutput = [] {
        std::string s;
        for (int i = 0; i < 3000; ++i) s += "line-" + std::to_string(i) + "\n";
        return s;
    }();
    const std::string truncated = thinking::runtime::truncateProcessOutput(bigOutput);
    check(truncated.contains("lines omitted") && truncated.contains("line-0\n") &&
              truncated.contains("line-2999"),
          "process.truncate.head_tail_marker");
    check(thinking::runtime::truncateProcessOutput("small\ntext") == "small\ntext",
          "process.truncate.small_unchanged");
    auto lines = provider.perform(
        "process.exec",
        objectOf(
            {{"command", Json("i=1; while [ $i -le 2500 ]; do echo row$i; i=$((i+1)); done")}}),
        ctx);
    if (lines) {
        check(lines->find("stdout")->asString().contains("lines omitted") &&
                  lines->find("stdout")->asString().size() < 140000,
              "process.output_truncated");
    } else {
        check(false, "process.output_truncated");
    }

    const auto started = std::chrono::steady_clock::now();
    auto timed = provider.perform(
        "process.exec", objectOf({{"command", Json("sleep 5")}, {"timeoutMs", Json(120)}}), ctx);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    check(timed.has_value() && timed->find("timedOut") && timed->find("timedOut")->asBool() &&
              timed->find("killed") && timed->find("killed")->asBool() && elapsed < 3000,
          "process.timeout_kills_group");

    std::atomic<bool> cancelNow{false};
    std::thread canceller([&cancelNow] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        cancelNow.store(true);
    });
    EffectContext cancelCtx = ctx;
    cancelCtx.cancelled = [&cancelNow] { return cancelNow.load(); };
    const auto cancelStart = std::chrono::steady_clock::now();
    auto aborted = provider.perform(
        "process.exec", objectOf({{"command", Json("sleep 5")}, {"timeoutMs", Json(10000)}}),
        cancelCtx);
    canceller.join();
    const auto cancelElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - cancelStart)
                                   .count();
    check(!aborted.has_value() && aborted.error().code == "aborted" && cancelElapsed < 3000,
          "process.cancel_aborts");
    std::filesystem::remove_all(dir);
    return g_fail == 0 ? 0 : 1;
}
