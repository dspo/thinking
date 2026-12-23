#include <cstdio>
#include <string>

#include "kernel/common/json.h"
#include "runtime/js/pool.h"

using thinking::kernel::Json;
using thinking::runtime::js::JsPool;
using thinking::runtime::js::JsStepRequest;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

int main() {
    JsPool pool;
    JsStepRequest request;
    request.taskId = "t-1-0";
    request.sessionId = "session";
    request.phase = "run";
    request.script =
        "globalThis.counter = (globalThis.counter || 0) + 1;"
        "return {kind:'done', result:{counter: globalThis.counter, leak: typeof globalThis.leak}};";
    for (int i = 0; i < 5; ++i) {
        auto result = pool.runStep(request);
        check(result.has_value() && result->outcome.find("result")->find("counter")->asInt() == 1 &&
                  result->outcome.find("result")->find("leak")->asString() == "undefined",
              "js_isolation.counter_resets_each_step");
    }
    request.script = "globalThis.leak = 1; return {kind:'done', result: 1};";
    auto first = pool.runStep(request);
    request.script = "return {kind:'done', result: typeof globalThis.leak};";
    auto second = pool.runStep(request);
    check(first.has_value() && second.has_value() &&
              second->outcome.find("result")->asString() == "undefined",
          "js_isolation.global_not_shared_between_steps");
    request.script =
        "const a = ctx.random(); const b = Date.now(); await ctx.sleep(10);"
        "return {kind:'done', result:{a: Math.floor(a*1000000), b, now: ctx.now()}};";
    request.nowMs = 500;
    auto r1 = pool.runStep(request);
    auto r2 = pool.runStep(request);
    check(r1.has_value() && r2.has_value() &&
              thinking::kernel::canonical(r1->outcome) == thinking::kernel::canonical(r2->outcome),
          "js_isolation.deterministic_environment_per_step");
    auto stats = pool.stats();
    check(stats.runtimesCreated == stats.runtimesDisposed &&
              stats.contextsCreated == stats.contextsDisposed && stats.runtimesCreated == 9,
          "js_isolation.contexts_disposed_no_leak");
    return g_fail == 0 ? 0 : 1;
}
