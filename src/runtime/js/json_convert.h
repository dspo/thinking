#pragma once

#include <quickjs.h>

#include <cstdint>
#include <string>

#include "kernel/common/json.h"

namespace thinking::runtime::js {

// Json -> JSValue 直接递归转换：跳过 canonical 文本序列化与 JS_ParseJSON，
// 对大 session 快照/effect 结果可显著减少每次 step 的 CPU 与临时内存。
// 所有权：返回 owned JSValue（异常时返回 JS_EXCEPTION）。
inline JSValue jsonToJsValueInner(JSContext *ctx, const kernel::Json &json, int depth) {
    if (depth > 512) return JS_ThrowRangeError(ctx, "JSON nesting too deep");
    if (json.isNull()) return JS_NULL;
    if (json.isBool()) return JS_NewBool(ctx, static_cast<int>(json.asBool()));
    if (json.isInt()) return JS_NewInt64(ctx, json.asInt());
    if (json.isString()) {
        const std::string &text = json.asString();
        return JS_NewStringLen(ctx, text.data(), text.size());
    }
    if (json.isArray()) {
        const auto &items = json.asArray();
        JSValue array = JS_NewArray(ctx);
        if (JS_IsException(array)) return array;
        for (std::size_t i = 0; i < items.size(); ++i) {
            JSValue item = jsonToJsValueInner(ctx, items[i], depth + 1);
            if (JS_IsException(item)) {
                JS_FreeValue(ctx, array);
                return item;
            }
            const std::uint64_t index = i;
            if (index > 0xFFFFFFFFULL) {
                JS_FreeValue(ctx, item);
                JS_FreeValue(ctx, array);
                return JS_ThrowRangeError(ctx, "JSON array too long");
            }
            if (JS_SetPropertyUint32(ctx, array, static_cast<std::uint32_t>(index), item) < 0) {
                JS_FreeValue(ctx, array);
                return JS_EXCEPTION;
            }
        }
        return array;
    }
    if (json.isObject()) {
        const auto &object = json.asObject();
        JSValue result = JS_NewObject(ctx);
        if (JS_IsException(result)) return result;
        for (const auto &[key, value] : object) {
            const JSAtom atom = JS_NewAtomLen(ctx, key.data(), key.size());
            if (atom == JS_ATOM_NULL) {
                JS_FreeValue(ctx, result);
                return JS_EXCEPTION;
            }
            JSValue item = jsonToJsValueInner(ctx, value, depth + 1);
            if (JS_IsException(item)) {
                JS_FreeAtom(ctx, atom);
                JS_FreeValue(ctx, result);
                return item;
            }
            const int setResult = JS_SetProperty(ctx, result, atom, item);
            JS_FreeAtom(ctx, atom);
            if (setResult < 0) {
                JS_FreeValue(ctx, result);
                return JS_EXCEPTION;
            }
        }
        return result;
    }
    return JS_NULL;
}

inline JSValue jsonToJsValue(JSContext *ctx, const kernel::Json &json) {
    return jsonToJsValueInner(ctx, json, 0);
}

}  // namespace thinking::runtime::js
