#include <cstring>

#include "runtime/js/modules/modules.h"

namespace thinking::runtime::js {

namespace {
constexpr const char *kCryptoModuleSource = R"JS(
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
export function sha256(data) {
  let text = data;
  if (typeof data !== "string") {
    if (data instanceof Uint8Array) {
      text = "";
      for (let i = 0; i < data.length; i++) text += String.fromCharCode(data[i]);
    } else {
      text = String(data);
    }
  }
  const r = globalThis.__engine_effect("crypto.sha256", { text }, "pure");
  if (!r || !r.ok) throw new Error(r && r.error ? r.error : "crypto.sha256 failed");
  return r.value && r.value.hex !== undefined ? r.value.hex : "";
}
export function randomBytes(n) {
  const r = globalThis.__engine_effect("crypto.randomBytes", { n }, "pure");
  if (!r || !r.ok) throw new Error(r && r.error ? r.error : "crypto.randomBytes failed");
  return decodeBase64(r.value && r.value.base64 !== undefined ? r.value.base64 : "");
}
)JS";
}  // namespace

JSModuleDef *loadCryptoModule(JSContext *ctx) {
    const JSValue ret = JS_Eval(ctx, kCryptoModuleSource, std::strlen(kCryptoModuleSource),
                                "engine:crypto", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(ret)) return nullptr;
    auto *module = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(ret));
    JS_FreeValue(ctx, ret);
    return module;
}

}  // namespace thinking::runtime::js
