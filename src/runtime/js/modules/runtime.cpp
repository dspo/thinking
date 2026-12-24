#include <cstring>

#include "runtime/js/modules/modules.h"

namespace thinking::runtime::js {

namespace {

constexpr const char *kRuntimeModuleSource = R"JS(
const ctx = globalThis.ctx;
function abortError() {
  const err = new Error("aborted");
  err.name = "AbortError";
  err.code = "aborted";
  return err;
}
export function now() { return ctx.now(); }
export function sleep(ms) { return ctx.sleep(ms); }
export function setTimeout(fn, ms, ...args) { return ctx.__setTimeout(fn, ms, args); }
export function clearTimeout(id) { return ctx.__clearTimeout(id); }
export function createAbortController() {
  const signal = globalThis.__makeSignal();
  const controller = {
    signal,
    abort() { signal._abort(); }
  };
  if (ctx.signal) {
    if (ctx.signal.aborted) controller.abort();
    else ctx.signal.addEventListener("abort", () => controller.abort());
  }
  return controller;
}
export function emit(type, payload) { ctx.emit(type, payload); }
export function log(level, msg) { ctx.log(level, msg); }
export function print(x) { ctx.log("info", String(x)); }
export function traceId() { return "trace"; }
export function abortErrorFactory() { return abortError(); }
)JS";

}  // namespace

JSModuleDef *loadRuntimeModule(JSContext *ctx) {
    const JSValue ret = JS_Eval(ctx, kRuntimeModuleSource, std::strlen(kRuntimeModuleSource),
                                "engine:runtime", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(ret)) return nullptr;
    auto *module = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(ret));
    JS_FreeValue(ctx, ret);
    return module;
}

}  // namespace thinking::runtime::js
