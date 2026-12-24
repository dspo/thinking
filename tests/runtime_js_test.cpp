#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "kernel/common/json.h"
#include "runtime/js/pool.h"
#include "support/timeout.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::js::JsLimits;
using thinking::runtime::js::JsPool;
using thinking::runtime::js::JsStepCallbacks;
using thinking::runtime::js::JsStepRequest;
using thinking::runtime::js::validateOutcomeJson;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static void testEvalAndIsolation() {
    JsPool pool;
    auto first = pool.eval("1 + 2");
    check(first.has_value() && first->isInt() && first->asInt() == 3, "js.eval.expression");
    auto obj = pool.eval("({a: 1, b: [true, null, 'x']})");
    check(obj.has_value() && obj->find("a")->asInt() == 1 && obj->find("b")->asArray().size() == 3,
          "js.eval.object_json");
    auto leak = pool.eval("globalThis.leaked = 42; leaked");
    check(leak.has_value() && leak->asInt() == 42, "js.eval.set_global");
    auto isolated = pool.eval("typeof globalThis.leaked");
    check(isolated.has_value() && isolated->asString() == "undefined",
          "js.isolation.fresh_context_each_call");
    auto date = pool.eval("({now: Date.now(), d: new Date().getTime()})", Json::object(), 5000);
    check(
        date.has_value() && date->find("now")->asInt() == 5000 && date->find("d")->asInt() == 5000,
        "js.eval.virtual_date");
    auto undef =
        pool.eval("[typeof fetch, typeof process, typeof require, typeof fs, typeof Buffer]");
    check(undef.has_value() && undef->asArray()[0].asString() == "undefined" &&
              undef->asArray()[1].asString() == "undefined" &&
              undef->asArray()[2].asString() == "undefined" &&
              undef->asArray()[3].asString() == "undefined" &&
              undef->asArray()[4].asString() == "undefined",
          "js.prelude.no_implicit_io_globals");
    auto error = pool.eval("throw new Error('boom')");
    check(!error.has_value() && error.error().code == "js_error", "js.eval.throw_error");
    auto syntax = pool.eval("function (");
    check(!syntax.has_value(), "js.eval.syntax_error");
    auto stats = pool.stats();
    check(stats.runtimesCreated == stats.runtimesDisposed &&
              stats.contextsCreated == stats.contextsDisposed && stats.runtimesCreated >= 7,
          "js.stats.disposed_every_context");
    const auto classIds = pool.classIds();
    check(!classIds.empty() && std::all_of(classIds.begin(), classIds.end(),
                                           [](std::uint64_t id) { return id != 0; }),
          "js.class_id.registered_each_runtime");

    JsPool pool2;
    auto secondPool = pool2.eval("2 + 3");
    check(secondPool.has_value() && secondPool->asInt() == 5 && pool2.classIds().size() == 1 &&
              pool2.classIds()[0] != 0,
          "js.multi_runtime_class_ids");
    JsPool bounded;
    for (int i = 0; i < 80; ++i) {
        auto many = bounded.eval("1");
        if (!many) {
            check(false, "js.class_id.bounded_eval");
            break;
        }
    }
    check(bounded.classIds().size() <= 32 && !bounded.classIds().empty(),
          "js.class_id.history_bounded");
}

static void testRealTimers() {
    ::unsetenv("THINKING_VIRTUAL_TIME");
    JsPool pool;
    {
        JsStepRequest request;
        request.taskId = "t-timer-0";
        request.sessionId = "timer";
        request.phase = "run";
        request.nowMs = 500;
        request.timeoutMs = 5000;
        request.script =
            "const t0 = Date.now();"
            "let fired = 0;"
            "const cancelled = await new Promise((resolve) => {"
            "  const h = setTimeout(() => { fired += 1; }, 15);"
            "  const ok = clearTimeout(h);"
            "  setTimeout(() => resolve(ok), 5);"
            "});"
            "const sum = await new Promise((resolve) => setTimeout((a, b) => resolve(a + b), 5, 2, "
            "3));"
            "await ctx.sleep(20);"
            "return {kind:'done', result:{cancelled, fired, sum, elapsed: Date.now() - t0, now: "
            "Date.now()}};";
        const auto started = std::chrono::steady_clock::now();
        auto result = pool.runStep(request);
        const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
        check(result.has_value(), "js.timer.real_step_ok");
        if (result) {
            const auto &r = result->outcome.find("result");
            check(r->find("cancelled")->asBool(), "js.timer.clear_timeout_returns_true");
            check(r->find("fired")->asInt() == 0, "js.timer.cleared_callback_not_called");
            check(r->find("sum")->asInt() == 5, "js.timer.set_timeout_args_forwarded");
            check(r->find("now")->asInt() == 530, "js.timer.virtual_clock_advances_on_fire");
            check(wallMs >= 25, "js.timer.real_wait_elapsed");
        }
    }
    {
        ::setenv("THINKING_VIRTUAL_TIME", "1", 1);
        JsStepRequest request;
        request.taskId = "t-timer-v-0";
        request.sessionId = "timer";
        request.phase = "run";
        request.nowMs = 100;
        request.script =
            "await ctx.sleep(40);"
            "const v = await new Promise((resolve) => setTimeout(() => resolve(Date.now()), 7));"
            "return {kind:'done', result:{now: Date.now(), v}};";
        const auto started = std::chrono::steady_clock::now();
        auto result = pool.runStep(request);
        const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
        ::unsetenv("THINKING_VIRTUAL_TIME");
        check(result.has_value() && result->outcome.find("result")->find("now")->asInt() == 147 &&
                  result->outcome.find("result")->find("v")->asInt() == 147 &&
                  wallMs < thinking::test::scaledTimeout(30).count(),
              "js.timer.virtual_time_fast_forward");
    }
}

static void testRandomAndSleep() {
    JsPool pool;
    JsStepRequest request;
    request.taskId = "t-1-0";
    request.sessionId = "s";
    request.phase = "run";
    request.nowMs = 1000;
    request.script =
        "const r1 = Math.floor(ctx.random() * 1000000000);"
        "const r2 = Math.floor(ctx.random() * 1000000000);"
        "await ctx.sleep(50); await ctx.sleep(25);"
        "return {kind:'done', result:{r1, r2, now: ctx.now(), date: Date.now()}};";
    auto first = pool.runStep(request);
    auto second = pool.runStep(request);
    check(first.has_value() && second.has_value(), "js.step.sleep_ok");
    if (first && second) {
        check(first->outcome.find("result")->find("now")->asInt() == 1075 &&
                  first->outcome.find("result")->find("date")->asInt() == 1075 &&
                  first->nowMs == 1075,
              "js.step.virtual_clock_sleep_advances");
        const auto &res1 = *first->outcome.find("result");
        check(res1.find("r1")->isInt(), "js.step.random_is_integer_after_floor");
        auto str1 = thinking::kernel::canonical(first->outcome);
        auto str2 = thinking::kernel::canonical(second->outcome);
        check(str1 == str2, "js.step.seeded_random_reproducible");
    }
    JsStepRequest different = request;
    different.phase = "other";
    auto third = pool.runStep(different);
    check(third.has_value() && first.has_value() &&
              thinking::kernel::canonical(first->outcome) !=
                  thinking::kernel::canonical(third->outcome),
          "js.step.seed_depends_on_task_phase");
}

static void testStepCtxAndOutcomeValidation() {
    JsPool pool;
    JsStepRequest request;
    request.taskId = "t-2-0";
    request.sessionId = "sess";
    request.phase = "run";
    request.checkpoint = objectOf({{"step", Json(2)}});
    request.script =
        "ctx.log('info','hello');"
        "ctx.appendEntry('user',{message:{role:'user',content:'draft'}});"
        "ctx.setDoc('x.demo.note',1,{n:1});"
        "ctx.emitSignal('sig','sig-name',1,{ok:true});"
        "ctx.emit('custom-event',{x:1});"
        "const r = await ctx.effect('fs.read',{path:'/x'});"
        "const ordNow = ctx.nextEffectOrdinal();"
        "const ordPhase = ctx.nextEffectOrdinal('request');"
        "return {kind:'done', result:{r, ordNow, ordPhase, checkpoint: ctx.checkpoint, phase: "
        "ctx.phase}};";
    JsStepCallbacks callbacks;
    bool effectCalled = false;
    bool ordinalPhaseSeen = false;
    bool eventCalled = false;
    callbacks.onEvent = [&eventCalled](const std::string &type, const Json &payload) {
        eventCalled = type == "custom-event" && payload.find("x") != nullptr &&
                      payload.find("x")->asInt() == 1;
    };
    callbacks.effect = [&effectCalled](const std::string &kind, const Json &args,
                                       const std::string &cls) {
        (void)cls;
        effectCalled = true;
        check(kind == "fs.read" && args.find("path")->asString() == "/x",
              "js.step.effect_bridge_args");
        return objectOf({{"ok", Json(true)}, {"value", objectOf({{"content", Json("data")}})}});
    };
    callbacks.nextEffectOrdinal = [&ordinalPhaseSeen](const std::string &phase) -> std::int64_t {
        if (phase.empty()) return 3;
        ordinalPhaseSeen = phase == "request";
        return 9;
    };
    auto result = pool.runStep(request, callbacks);
    check(result.has_value() && effectCalled, "js.step.ctx_effect_and_drafts");
    if (result) {
        check(result->draftOps.size() == 3 && eventCalled, "js.step.draft_ops_count");
        check(result->logs.size() == 1 && result->logs[0].find("msg")->asString() == "hello",
              "js.step.logs");
        check(result->outcome.find("result")->find("r")->find("ok")->asBool(),
              "js.step.effect_result_in_outcome");
        check(result->outcome.find("result")->find("checkpoint")->find("step")->asInt() == 2,
              "js.step.checkpoint_visible");
        check(result->outcome.find("result")->find("ordNow")->asInt() == 3 &&
                  result->outcome.find("result")->find("ordPhase")->asInt() == 9 &&
                  ordinalPhaseSeen,
              "js.step.next_effect_ordinal");
    }

    check(validateOutcomeJson(objectOf({{"kind", Json("done")}})).has_value(),
          "js.outcome.done_valid");
    check(validateOutcomeJson(objectOf({{"kind", Json("yield")}, {"nextPhase", Json("x")}}))
              .has_value(),
          "js.outcome.yield_valid");
    check(validateOutcomeJson(
              objectOf({{"kind", Json("waiting")},
                        {"waitingOn", thinking::kernel::arrayOf({Json("signal:x")})}}))
              .has_value(),
          "js.outcome.waiting_valid");
    check(!validateOutcomeJson(objectOf({{"kind", Json("sleeping")}})).has_value(),
          "js.outcome.sleeping_requires_until");
    check(!validateOutcomeJson(objectOf({{"kind", Json("bogus")}})).has_value(),
          "js.outcome.bad_kind");
    check(!validateOutcomeJson(
               objectOf({{"kind", Json("waiting")}, {"waitingOn", thinking::kernel::arrayOf({})}}))
               .has_value(),
          "js.outcome.waiting_nonempty");
    check(!validateOutcomeJson(Json(1)).has_value(), "js.outcome.not_object");
    JsStepRequest invalid = request;
    invalid.script = "return {kind:'bogus'};";
    auto invalidResult = pool.runStep(invalid);
    check(!invalidResult.has_value() && invalidResult.error().code == "invalid_outcome",
          "js.step.invalid_outcome_rejected");
}

static void testTimeoutAndMemoryLimit() {
    JsLimits timeoutLimits;
    timeoutLimits.timeoutMs = 25;
    JsPool timeoutPool(timeoutLimits);
    JsStepRequest loop;
    loop.taskId = "t-3-0";
    loop.phase = "run";
    loop.script = "while (true) {}";
    auto timedOut = timeoutPool.runStep(loop);
    check(!timedOut.has_value() && timedOut.error().code == "timeout", "js.step.timeout_interrupt");
    auto stats = timeoutPool.stats();
    check(stats.runtimesCreated == stats.runtimesDisposed &&
              stats.contextsCreated == stats.contextsDisposed,
          "js.step.timeout_cleanup");

    JsLimits memoryLimits;
    memoryLimits.memoryLimitBytes =
        static_cast<std::size_t>(16U) * static_cast<std::size_t>(1024U) * 1024U;
    JsPool memoryPool(memoryLimits);
    JsStepRequest oom;
    oom.taskId = "t-4-0";
    oom.phase = "run";
    oom.script =
        "let a = []; for (let i = 0; i < 100000; i++) a.push(new ArrayBuffer(1024));"
        "return {kind:'done'};";
    auto oomResult = memoryPool.runStep(oom);
    check(!oomResult.has_value(), "js.step.memory_limit_enforced");
    if (!oomResult.has_value()) {
        const bool oomShape = oomResult.error().code == "out_of_memory" ||
                              oomResult.error().message.contains("memory");
        const bool shapeAccepted = oomShape || oomResult.error().code == "js_error";
        check(shapeAccepted && !oomResult.error().message.empty(),
              "js.step.memory_limit_error_shape");
    }
    auto memStats = memoryPool.stats();
    check(memStats.runtimesCreated == memStats.runtimesDisposed, "js.step.oom_cleanup");
}

int main() {
    testEvalAndIsolation();
    testRandomAndSleep();
    testStepCtxAndOutcomeValidation();
    testTimeoutAndMemoryLimit();
    testRealTimers();
    return g_fail == 0 ? 0 : 1;
}
