#include <cstring>

#include "runtime/js/modules/modules.h"

namespace thinking::runtime::js {

namespace {
constexpr const char *kNetModuleSource = R"JS(
function abortError() {
  const err = new Error("aborted");
  err.name = "AbortError";
  err.code = "aborted";
  return err;
}
export async function fetch(req) {
  if (!req || typeof req.url !== "string" || req.url.length === 0) {
    throw new Error("invalid request: url required");
  }
  const signal = req.signal;
  if (signal && signal.aborted) throw abortError();
  const method = (req.method || (req.body !== undefined ? "POST" : "GET")).toUpperCase();
  const cls = (method === "GET" || method === "HEAD") ? "idempotent" : "atMostOnce";
  const args = { url: req.url, method };
  if (req.headers !== undefined) args.headers = req.headers;
  if (req.body !== undefined) args.body = req.body;
  const r = globalThis.__engine_effect("net.fetch", args, cls);
  if (!r || !r.ok) {
    const message = r && r.error ? r.error : "net.fetch failed";
    const err = new Error(message);
    if (message === "aborted" || message === "AbortError") { err.name = "AbortError"; err.code = "aborted"; }
    throw err;
  }
  const value = r.value || {};
  const headers = {};
  if (value.headers) {
    for (const key of Object.keys(value.headers)) headers[key.toLowerCase()] = value.headers[key];
  }
  return { status: value.status === undefined ? 0 : value.status, headers, body: value.body === undefined ? "" : value.body };
}
)JS";
}  // namespace

JSModuleDef *loadNetModule(JSContext *ctx) {
    const JSValue ret = JS_Eval(ctx, kNetModuleSource, std::strlen(kNetModuleSource), "engine:net",
                                JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(ret)) return nullptr;
    auto *module = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(ret));
    JS_FreeValue(ctx, ret);
    return module;
}

}  // namespace thinking::runtime::js
