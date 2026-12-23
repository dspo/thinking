#include <cstring>

#include "runtime/js/modules/modules.h"

namespace thinking::runtime::js {

namespace {
constexpr const char *kGrantedModuleSource = R"JS(
function call(kind, args, cls) {
  const r = globalThis.__engine_effect(kind, args, cls);
  if (!r || !r.ok) throw new Error(r && r.error ? r.error : kind + " failed");
  return r.value || {};
}
export function read(path) { return call("granted.read", { path }, "pure").content; }
export function write(path, content) { call("granted.write", { path, content }, "idempotent"); }
export function readStore(name, key) {
  const value = call("granted.readStore", { name, key }, "pure").value;
  return value === undefined || value === null ? "" : value;
}
export function writeStore(name, key, value) {
  call("granted.writeStore", { name, key, value }, "idempotent");
}
)JS";
}  // namespace

JSModuleDef *loadGrantedModule(JSContext *ctx) {
    const JSValue ret = JS_Eval(ctx, kGrantedModuleSource, std::strlen(kGrantedModuleSource),
                                "engine:granted", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(ret)) return nullptr;
    auto *module = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(ret));
    JS_FreeValue(ctx, ret);
    return module;
}

}  // namespace thinking::runtime::js
