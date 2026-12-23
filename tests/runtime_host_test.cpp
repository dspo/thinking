#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/ids.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/state/apply.h"
#include "kernel/task/scheduler.h"
#include "thinking/host.h"
#include "thinking/version.h"

using thinking::CommandEnvelope;
using thinking::Host;
using thinking::HostOptions;
using thinking::kernel::applyCommit;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::Session;
using thinking::kernel::taskId;
using thinking::kernel::TaskOp;
using thinking::kernel::wakeState;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string tempRoot(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-host-test-" + tag);
    std::filesystem::remove_all(dir);
    return dir.string();
}

static std::unique_ptr<Host> makeHost(const std::string &root) {
    std::filesystem::create_directories(root);
    const std::string emptyManifest = root + "/empty-manifest.json";
    const auto manifestWritten = thinking::kernel::writeAtomicFile(emptyManifest, "[]");
    check(manifestWritten.has_value(), "host.setup.empty_manifest");
    HostOptions options;
    options.sessionsRoot = root;
    options.builtinsBundlePath = emptyManifest;
    options.clock = [] { return 1700000000000LL; };
    auto host = Host::create(options);
    check(host.has_value(), "host.create");
    return host ? std::move(*host) : nullptr;
}

static void testCreateListWake() {
    const std::string root = tempRoot("basic");
    auto host = makeHost(root);
    if (!host) return;
    check(std::string(THINKING_VERSION) == "0.1.0", "host.version_macro");
    check(thinking::kCApiVersion == 1 && thinking::kVersionMajor == 0, "host.version_constants");

    CommandEnvelope create;
    create.id = 1;
    create.cmd = "createSession";
    create.args = objectOf({{"cwd", Json("/tmp/project")},
                            {"title", Json("My Session")},
                            {"model", Json("claude-test")},
                            {"provider", Json("mock")}});
    auto created = host->submit(create);
    check(created.has_value(), "host.create_session");
    std::string sessionId;
    if (created) {
        sessionId = created->find("sessionId")->asString();
        check(sessionId.size() == 36 && sessionId[14] == '7', "host.create_session_uuidv7");
    }

    CommandEnvelope list;
    list.id = 2;
    list.cmd = "listSessions";
    auto listed = host->submit(list);
    check(listed.has_value() && listed->find("sessions")->isArray() &&
              listed->find("sessions")->asArray().size() == 1,
          "host.list_sessions");
    if (listed) {
        const auto &item = listed->find("sessions")->asArray()[0];
        check(item.find("sessionId")->asString() == sessionId &&
                  item.find("title")->asString() == "My Session" &&
                  item.find("cwd")->asString() == "/tmp/project" &&
                  item.find("model")->asString() == "claude-test",
              "host.list_session_summary");
    }

    CommandEnvelope wake;
    wake.id = 3;
    wake.cmd = "wakeState";
    wake.args = objectOf({{"session", Json(sessionId)}});
    auto idle = host->submit(wake);
    check(idle.has_value() && !idle->find("active")->asBool() && idle->find("at")->isNull(),
          "host.wake_state_idle");

    {
        auto session =
            Session::openWritable(thinking::kernel::SessionStore(root).sessionPath(sessionId));
        check(session.has_value(), "host.open_for_task");
        if (session) {
            TaskOp createTask;
            createTask.type = "create";
            createTask.id = taskId(session->state().seq + 1, 0);
            createTask.name = "generation";
            createTask.version = "1.0.0";
            createTask.phase = "run";
            check(session->commit({Op{createTask}}).has_value(), "host.commit_pending_task");
        }
    }
    auto active = host->wakeState(sessionId);
    check(active.has_value() && active->find("active")->asBool() && active->find("at")->isNull(),
          "host.wake_state_pending_active");
    auto missing = host->wakeState("0190f0e0-0000-7000-8000-000000000999");
    check(!missing.has_value() && missing.error().code == "not_found", "host.wake_missing");
    auto missingArg = host->submit(CommandEnvelope{4, "wakeState", Json::object()});
    check(!missingArg.has_value() && missingArg.error().code == "invalid_args",
          "host.wake_missing_arg");
}

static void testPollAndEvents() {
    const std::string root = tempRoot("poll");
    auto host = makeHost(root);
    if (!host) return;
    const auto start = std::chrono::steady_clock::now();
    auto empty = host->poll(8, 30);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    check(empty.has_value() && empty->empty(), "host.poll_timeout_empty");
    check(elapsed >= 20, "host.poll_blocks_until_timeout");
    auto immediate = host->poll(8, 0);
    check(immediate.has_value() && immediate->empty(), "host.poll_nonblocking_empty");
    auto zeroMax = host->poll(0, 50);
    check(zeroMax.has_value() && zeroMax->empty(), "host.poll_zero_max_returns_empty");

    host->pushEvent(objectOf({{"type", Json("wake")}, {"active", Json(false)}}));
    host->pushEvent(objectOf({{"type", Json("event")}, {"name", Json("one")}}));
    host->pushEvent(objectOf({{"type", Json("event")}, {"name", Json("two")}}));
    auto first = host->poll(2, 0);
    check(first.has_value() && first->size() == 2 &&
              (*first)[0].find("type")->asString() == "wake" &&
              (*first)[1].find("name")->asString() == "one",
          "host.poll_fifo_limit");
    auto second = host->poll(5, 0);
    check(
        second.has_value() && second->size() == 1 && (*second)[0].find("name")->asString() == "two",
        "host.poll_remaining");
}

static void testConcurrentSubmitAndCommands() {
    const std::string root = tempRoot("concurrent");
    auto host = makeHost(root);
    if (!host) return;
    constexpr int kThreads = 8;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    std::atomic<int> okCount{0};
    std::vector<std::string> ids;
    std::mutex idsMutex;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&host, &okCount, &ids, &idsMutex, i] {
            CommandEnvelope cmd;
            cmd.id = static_cast<std::uint32_t>(100 + i);
            cmd.cmd = "createSession";
            cmd.args =
                objectOf({{"cwd", Json("/tmp")}, {"title", Json("session-" + std::to_string(i))}});
            auto result = host->submit(cmd);
            if (result && result->find("sessionId") && result->find("sessionId")->isString()) {
                std::scoped_lock lock(idsMutex);
                ids.push_back(result->find("sessionId")->asString());
                okCount.fetch_add(1);
            }
        });
    }
    for (auto &thread : threads) thread.join();
    check(okCount.load() == kThreads, "host.concurrent_all_ok");
    std::set<std::string> uniqueIds(ids.begin(), ids.end());
    check(uniqueIds.size() == static_cast<std::size_t>(kThreads), "host.concurrent_unique_ids");
    auto listed = host->submit(CommandEnvelope{1, "listSessions", Json::object()});
    check(listed.has_value() &&
              listed->find("sessions")->asArray().size() == static_cast<std::size_t>(kThreads),
          "host.concurrent_serialized_sessions");

    auto forkMissing = host->submit(CommandEnvelope{2, "fork", Json::object()});
    check(!forkMissing.has_value() && forkMissing.error().code == "invalid_args",
          "host.fork_missing_session_arg");
    auto unknown = host->submit(CommandEnvelope{3, "doesNotExist", Json::object()});
    check(!unknown.has_value() && unknown.error().code == "unknown_command",
          "host.unknown_command");
    auto badOptions = Host::create(HostOptions{});
    check(!badOptions.has_value() && badOptions.error().code == "invalid_options",
          "host.missing_sessions_root");
}

static void testShutdownIdempotent() {
    const std::string root = tempRoot("shutdown");
    auto host = makeHost(root);
    if (!host) return;
    host->pushEvent(objectOf({{"type", Json("event")}}));
    auto first = host->shutdown();
    check(first.has_value(), "host.shutdown_first");
    auto after = host->submit(CommandEnvelope{1, "listSessions", Json::object()});
    check(!after.has_value() && after.error().code == "shutting_down",
          "host.submit_after_shutdown");
    auto remaining = host->poll(4, 0);
    check(remaining.has_value() && remaining->size() == 1, "host.poll_after_shutdown_remaining");
    auto again = host->shutdown();
    check(again.has_value(), "host.shutdown_idempotent");
    auto emptyAfter = host->poll(4, 10);
    check(emptyAfter.has_value() && emptyAfter->empty(), "host.poll_after_drained");
}

int main() {
    testCreateListWake();
    testPollAndEvents();
    testConcurrentSubmitAndCommands();
    testShutdownIdempotent();
    return g_fail == 0 ? 0 : 1;
}
