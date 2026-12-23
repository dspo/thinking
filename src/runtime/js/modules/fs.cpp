#include <cstring>

#include "runtime/js/modules/modules.h"

namespace thinking::runtime::js {

namespace {
constexpr const char *kFsModuleSource = R"JS(
const B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
function decodeBase64(text) {
  const clean = String(text || "").replace(/[^A-Za-z0-9+/=]/g, "");
  const out = [];
  for (let i = 0; i < clean.length; i += 4) {
    const a = B64.indexOf(clean[i]);
    const b = B64.indexOf(clean[i + 1]);
    const c = clean[i + 2] === "=" || clean[i + 2] === undefined ? -1 : B64.indexOf(clean[i + 2]);
    const d = clean[i + 3] === "=" || clean[i + 3] === undefined ? -1 : B64.indexOf(clean[i + 3]);
    if (a < 0 || b < 0) break;
    out.push((a << 2) | (b >> 4));
    if (c >= 0) out.push(((b & 15) << 4) | (c >> 2));
    if (c >= 0 && d >= 0) out.push(((c & 3) << 6) | d);
  }
  return new Uint8Array(out);
}
function call(kind, args, cls) {
  const r = globalThis.__engine_effect(kind, args, cls);
  if (!r || !r.ok) {
    const err = new Error(r && r.error ? r.error : kind + " failed");
    if (r && r.error === "fence_denied") err.code = "fence_denied";
    throw err;
  }
  return r.value;
}
export function read_file(path, offset, limit) {
  const args = { path };
  if (offset !== undefined) args.offset = offset;
  if (limit !== undefined) args.limit = limit;
  const value = call("fs.read", args, "pure") || {};
  return value.content === undefined ? "" : value.content;
}
export function readBytes(path) {
  const value = call("fs.readBytes", { path }, "pure") || {};
  return decodeBase64(value.dataBase64);
}
export function write_file(path, content) {
  const value = call("fs.write", { path, content }, "idempotent") || {};
  return value.bytes;
}
export function file_info(path) { return call("fs.fileInfo", { path }, "pure"); }
export function list_dir(path) { return call("fs.listDir", { path }, "pure"); }
export function create_dir(path) { return call("fs.createDir", { path }, "idempotent"); }
export function remove(path) { return call("fs.remove", { path }, "atMostOnce"); }
export function absolute_path(path) { return (call("fs.absolutePath", { path }, "pure") || {}).abs; }
export function exists(path) { return !!(call("fs.exists", { path }, "pure") || {}).exists; }
)JS";
}  // namespace

JSModuleDef *loadFsModule(JSContext *ctx) {
    const JSValue ret = JS_Eval(ctx, kFsModuleSource, std::strlen(kFsModuleSource), "engine:fs",
                                JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(ret)) return nullptr;
    auto *module = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(ret));
    JS_FreeValue(ctx, ret);
    return module;
}

}  // namespace thinking::runtime::js
