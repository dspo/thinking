#include "runtime/js/context.h"

#include <quickjs.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "kernel/common/hash.h"
#include "kernel/signal/sha256.h"
#include "runtime/js/modules/modules.h"
#include "runtime/textfile/hashline.h"
#include "thinking_embedded_prelude.h"

static_assert(QJS_VERSION_MAJOR == 0 && QJS_VERSION_MINOR == 18,
              "thinking runtime requires host-provided quickjs-ng 0.18.x");

namespace thinking::runtime::js {

namespace {

struct JsVal {
    JSContext *ctx = nullptr;
    JSValue value = JS_UNDEFINED;

    JsVal(JSContext *context, JSValue val) : ctx(context), value(val) {}
    ~JsVal() {
        if (ctx != nullptr) JS_FreeValue(ctx, value);
    }
    JsVal(const JsVal &) = delete;
    JsVal &operator=(const JsVal &) = delete;
    JsVal(JsVal &&other) noexcept : ctx(other.ctx), value(other.value) {
        other.ctx = nullptr;
        other.value = JS_UNDEFINED;
    }
    JsVal &operator=(JsVal &&other) noexcept {
        if (this != &other) {
            if (ctx != nullptr) JS_FreeValue(ctx, value);
            ctx = other.ctx;
            value = other.value;
            other.ctx = nullptr;
            other.value = JS_UNDEFINED;
        }
        return *this;
    }
    [[nodiscard]] JSValue get() const { return value; }
    [[nodiscard]] JSValue release() {
        const JSValue result = value;
        ctx = nullptr;
        value = JS_UNDEFINED;
        return result;
    }
};

struct EvalTimer {
    std::int32_t id = 0;
    bool sleep = false;
    std::chrono::steady_clock::time_point due;
    // sleep: 触发时 virtualNow += virtualMs；setTimeout: 触发时 virtualNow=max(now, virtualMs 截止点)
    std::int64_t virtualMs = 0;
    JSValue fn = JS_UNDEFINED;
    std::vector<JSValue> args;
};

void releaseTimerValues(JSContext *ctx, EvalTimer &timer) {
    if (ctx == nullptr) return;
    if (!JS_IsUndefined(timer.fn)) {
        JS_FreeValue(ctx, timer.fn);
        timer.fn = JS_UNDEFINED;
    }
    for (const JSValue arg : timer.args) JS_FreeValue(ctx, arg);
    timer.args.clear();
}

struct EvalState {
    JSContext *ctx = nullptr;
    EvalHooks hooks;
    std::int64_t virtualNow = 0;
    std::uint64_t randomState0 = 0;
    std::uint64_t randomState1 = 0;
    std::chrono::steady_clock::time_point deadline;
    std::int64_t timeoutMs = 0;
    bool timedOut = false;
    bool virtualTime = false;
    std::int32_t nextTimerId = 1;
    std::vector<EvalTimer> timers;
    std::optional<kernel::Error> callbackError;
    std::vector<kernel::Op> draftOps;
    std::vector<kernel::Json> logs;

    ~EvalState() {
        for (auto &timer : timers) releaseTimerValues(ctx, timer);
    }
    EvalState() = default;
    EvalState(const EvalState &) = delete;
    EvalState &operator=(const EvalState &) = delete;
};

bool virtualTimeMode() {
    const char *env = std::getenv("THINKING_VIRTUAL_TIME");
    if (env == nullptr || *env == '\0') return false;
    const std::string_view value(env);
    return value != "0" && value != "false" && value != "off";
}

thread_local EvalState *g_state = nullptr;

std::uint64_t nextRandom(EvalState *state) {
    std::uint64_t x = state->randomState0;
    const std::uint64_t y = state->randomState1;
    state->randomState0 = y;
    x ^= x << 23U;
    state->randomState1 = x ^ y ^ (x >> 17U) ^ (y >> 26U);
    return state->randomState1 + y;
}

double randomDouble(EvalState *state) {
    return static_cast<double>(nextRandom(state) >> 11U) * (1.0 / 9007199254740992.0);
}

std::string errorMessage(JSContext *ctx) {
    JsVal exception(ctx, JS_GetException(ctx));
    if (JS_IsUndefined(exception.get()) || JS_IsNull(exception.get())) return "js exception";
    if (JS_IsObject(exception.get())) {
        JsVal name(ctx, JS_GetPropertyStr(ctx, exception.get(), "name"));
        JsVal message(ctx, JS_GetPropertyStr(ctx, exception.get(), "message"));
        std::string nameText;
        std::string messageText;
        if (const char *text = JS_ToCString(ctx, name.get()); text != nullptr) {
            nameText = text;
            JS_FreeCString(ctx, text);
        }
        if (const char *text = JS_ToCString(ctx, message.get()); text != nullptr) {
            messageText = text;
            JS_FreeCString(ctx, text);
        }
        if (!messageText.empty()) {
            return nameText.empty() ? messageText : nameText + ": " + messageText;
        }
    }
    size_t len = 0;
    const char *text = JS_ToCStringLen(ctx, &len, exception.get());
    if (text == nullptr) return "js exception";
    std::string message(text, len);
    JS_FreeCString(ctx, text);
    return message;
}

std::expected<kernel::Json, kernel::Error> valueToJson(JSContext *ctx, JSValueConst value) {
    JsVal stringified(ctx, JS_JSONStringify(ctx, value, JS_UNDEFINED, JS_UNDEFINED));
    if (JS_IsException(stringified.get())) {
        return std::unexpected(kernel::Error{"js_error", errorMessage(ctx)});
    }
    if (JS_IsUndefined(stringified.get())) return kernel::Json(nullptr);
    size_t len = 0;
    const char *text = JS_ToCStringLen(ctx, &len, stringified.get());
    if (text == nullptr) {
        return std::unexpected(kernel::Error{"js_error", "cannot stringify js value"});
    }
    std::string body(text, len);
    JS_FreeCString(ctx, text);
    auto parsed = kernel::parseJson(body);
    if (!parsed) {
        return std::unexpected(kernel::Error{"js_error", "js JSON invalid"});
    }
    return *parsed;
}

kernel::Json argJson(JSContext *ctx, int argc, JSValueConst *argv, int index,
                     kernel::Json fallback = kernel::Json()) {
    if (index >= argc) return fallback;
    auto converted = valueToJson(ctx, argv[index]);
    return converted ? *converted : fallback;
}

std::string argString(JSContext *ctx, int argc, JSValueConst *argv, int index) {
    if (index >= argc) return {};
    const char *text = JS_ToCString(ctx, argv[index]);
    if (text == nullptr) return {};
    std::string result(text);
    JS_FreeCString(ctx, text);
    return result;
}

JSValue jsonToJs(JSContext *ctx, const kernel::Json &json) {
    const std::string text = kernel::canonical(json);
    return JS_ParseJSON(ctx, text.c_str(), text.size(), "<json>");
}

JSValue makeResolvedPromise(JSContext *ctx, JSValue ownedValue) {
    JSValue funcs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    const JSValue promise = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(promise)) {
        JS_FreeValue(ctx, ownedValue);
        return promise;
    }
    JSValue argv[1] = {ownedValue};
    const JSValue callResult = JS_Call(ctx, funcs[0], JS_UNDEFINED, 1, argv);
    if (JS_IsException(callResult)) {
        JS_FreeValue(ctx, promise);
        JS_FreeValue(ctx, ownedValue);
        JS_FreeValue(ctx, funcs[0]);
        JS_FreeValue(ctx, funcs[1]);
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, callResult);
    JS_FreeValue(ctx, ownedValue);
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    return promise;
}

JSValue makeResolvedPromiseJson(JSContext *ctx, const kernel::Json &json) {
    return makeResolvedPromise(ctx, jsonToJs(ctx, json));
}

std::optional<kernel::Op> parseDraftOp(const kernel::Json &json, EvalState *state) {
    auto parsed = kernel::parseOp(json);
    if (!parsed) {
        state->callbackError = parsed.error();
        return std::nullopt;
    }
    return *parsed;
}

JSValue jsNow(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_state == nullptr) return JS_NewInt64(ctx, 0);
    return JS_NewInt64(ctx, g_state->virtualNow);
}

JSValue jsCurrentSeq(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_state == nullptr || !g_state->hooks.sessionSeq) return JS_NewInt64(ctx, 0);
    return JS_NewInt64(ctx, g_state->hooks.sessionSeq());
}

JSValue jsRandom(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_state == nullptr) return JS_NewFloat64(ctx, 0.0);
    return JS_NewFloat64(ctx, randomDouble(g_state));
}

JSValue jsSleep(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return makeResolvedPromise(ctx, JS_UNDEFINED);
    std::int64_t ms = 0;
    if (argc > 0) JS_ToInt64(ctx, &ms, argv[0]);
    if (ms <= 0 || g_state->virtualTime) {
        if (ms > 0) g_state->virtualNow += ms;
        return makeResolvedPromise(ctx, JS_UNDEFINED);
    }
    JSValue funcs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    const JSValue promise = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(promise)) return promise;
    EvalTimer timer;
    timer.id = g_state->nextTimerId++;
    timer.sleep = true;
    timer.due = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    timer.virtualMs = ms;
    timer.fn = funcs[0];
    g_state->timers.push_back(std::move(timer));
    JS_FreeValue(ctx, funcs[1]);
    return promise;
}

JSValue jsSetTimeout(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr || argc == 0 || !JS_IsFunction(ctx, argv[0])) {
        return JS_NewInt32(ctx, 0);
    }
    std::int64_t ms = 0;
    if (argc > 1) JS_ToInt64(ctx, &ms, argv[1]);
    ms = std::max<std::int64_t>(ms, 0);
    EvalTimer timer;
    timer.id = g_state->nextTimerId++;
    timer.sleep = false;
    timer.due = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    timer.virtualMs = g_state->virtualNow + ms;
    timer.fn = JS_DupValue(ctx, argv[0]);
    if (argc > 2) {
        const JSValue extra = argv[2];
        const bool isArray = JS_IsArray(extra);
        if (isArray) {
            JsVal lengthVal(ctx, JS_GetPropertyStr(ctx, extra, "length"));
            std::int64_t length = 0;
            if (!JS_IsException(lengthVal.get())) JS_ToInt64(ctx, &length, lengthVal.get());
            const std::int64_t cap = std::min<std::int64_t>(length, 64);
            for (std::int64_t i = 0; i < cap; ++i) {
                JSValue item = JS_GetPropertyUint32(ctx, extra, static_cast<std::uint32_t>(i));
                if (JS_IsException(item)) break;
                timer.args.push_back(item);
            }
        } else {
            for (int i = 2; i < argc; ++i) timer.args.push_back(JS_DupValue(ctx, argv[i]));
        }
    }
    const std::int32_t id = timer.id;
    g_state->timers.push_back(std::move(timer));
    return JS_NewInt32(ctx, id);
}

JSValue jsClearTimeout(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr || argc == 0) return JS_NewBool(ctx, false);
    std::int32_t id = 0;
    if (JS_ToInt32(ctx, &id, argv[0]) != 0) return JS_NewBool(ctx, false);
    for (auto it = g_state->timers.begin(); it != g_state->timers.end(); ++it) {
        if (it->id != id) continue;
        releaseTimerValues(ctx, *it);
        g_state->timers.erase(it);
        return JS_NewBool(ctx, true);
    }
    return JS_NewBool(ctx, false);
}

std::string effectClassArg(JSContext *ctx, int argc, JSValueConst *argv, int index) {
    if (index >= argc || !JS_IsObject(argv[index])) return "pure";
    JsVal cls(ctx, JS_GetPropertyStr(ctx, argv[index], "class"));
    if (JS_IsUndefined(cls.get())) return "pure";
    const char *text = JS_ToCString(ctx, cls.get());
    std::string result = text == nullptr ? "pure" : std::string(text);
    if (text != nullptr) JS_FreeCString(ctx, text);
    return result.empty() ? "pure" : result;
}

kernel::Json invokeEffect(const std::string &kind, const kernel::Json &args,
                          const std::string &cls) {
    if (g_state != nullptr && g_state->hooks.effect) {
        return g_state->hooks.effect(kind, args, cls);
    }
    return kernel::objectOf(
        {{"ok", kernel::Json(false)}, {"error", kernel::Json("no_effect_handler")}});
}

JSValue jsNextEffectOrdinal(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr || !g_state->hooks.nextEffectOrdinal) return JS_NewInt64(ctx, 0);
    const std::string phase = argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])
                                  ? argString(ctx, argc, argv, 0)
                                  : std::string();
    return JS_NewInt64(ctx, g_state->hooks.nextEffectOrdinal(phase));
}

JSValue jsEffect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return makeResolvedPromise(ctx, JS_UNDEFINED);
    const std::string kind = argString(ctx, argc, argv, 0);
    const kernel::Json args = argJson(ctx, argc, argv, 1);
    const std::string cls = effectClassArg(ctx, argc, argv, 2);
    return makeResolvedPromiseJson(ctx, invokeEffect(kind, args, cls));
}

JSValue jsEngineEffect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return JS_UNDEFINED;
    const std::string kind = argString(ctx, argc, argv, 0);
    const kernel::Json args = argJson(ctx, argc, argv, 1);
    std::string cls = argString(ctx, argc, argv, 2);
    if (cls.empty()) cls = "pure";
    return jsonToJs(ctx, invokeEffect(kind, args, cls));
}

JSModuleDef *moduleLoader(JSContext *ctx, const char *moduleName, void *) {
    return loadEngineModule(ctx, moduleName);
}

JSValue jsAppendEntry(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return JS_UNDEFINED;
    kernel::Json::Object obj{{"op", kernel::Json("entry")},
                             {"kind", kernel::Json(argString(ctx, argc, argv, 0))},
                             {"body", argJson(ctx, argc, argv, 1, kernel::Json::object())}};
    if (argc > 2 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        obj.emplace("parent", kernel::Json(argString(ctx, argc, argv, 2)));
    }
    auto op = parseDraftOp(kernel::Json(std::move(obj)), g_state);
    if (!op) return JS_ThrowTypeError(ctx, "invalid entry draft");
    g_state->draftOps.push_back(std::move(*op));
    return JS_UNDEFINED;
}

JSValue jsSetDoc(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return JS_UNDEFINED;
    int64_t version = 1;
    if (argc > 1) JS_ToInt64(ctx, &version, argv[1]);
    const kernel::Json obj =
        kernel::objectOf({{"op", kernel::Json("doc")},
                          {"name", kernel::Json(argString(ctx, argc, argv, 0))},
                          {"v", kernel::Json(version)},
                          {"value", argJson(ctx, argc, argv, 2, kernel::Json::object())}});
    auto op = parseDraftOp(obj, g_state);
    if (!op) return JS_ThrowTypeError(ctx, "invalid doc draft");
    g_state->draftOps.push_back(std::move(*op));
    return JS_UNDEFINED;
}

JSValue jsEmitSignal(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return JS_UNDEFINED;
    int64_t version = 1;
    if (argc > 2) JS_ToInt64(ctx, &version, argv[2]);
    const kernel::Json obj =
        kernel::objectOf({{"op", kernel::Json("signal")},
                          {"key", kernel::Json(argString(ctx, argc, argv, 0))},
                          {"name", kernel::Json(argString(ctx, argc, argv, 1))},
                          {"version", kernel::Json(version)},
                          {"value", argJson(ctx, argc, argv, 3)}});
    auto op = parseDraftOp(obj, g_state);
    if (!op) return JS_ThrowTypeError(ctx, "invalid signal draft");
    g_state->draftOps.push_back(std::move(*op));
    return JS_UNDEFINED;
}

JSValue jsEmit(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return JS_UNDEFINED;
    const std::string type = argString(ctx, argc, argv, 0);
    const kernel::Json payload = argJson(ctx, argc, argv, 1);
    const kernel::Json obj = kernel::objectOf(
        {{"op", kernel::Json("entry")},
         {"kind", kernel::Json("custom")},
         {"body",
          kernel::objectOf({{"customType", kernel::Json("event:" + type)}, {"data", payload}})}});
    auto op = parseDraftOp(obj, g_state);
    if (!op) return JS_ThrowTypeError(ctx, "invalid event draft");
    g_state->draftOps.push_back(std::move(*op));
    if (g_state->hooks.onEvent) g_state->hooks.onEvent(type, payload);
    return JS_UNDEFINED;
}

JSValue jsHash64(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string text = argString(ctx, argc, argv, 0);
    return JS_NewString(ctx, kernel::xxh3_hex(text).c_str());
}

JSValue jsSha256(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string text = argString(ctx, argc, argv, 0);
    return JS_NewString(ctx, kernel::sha256Hex(text).c_str());
}

JSValue jsTag32(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string text = argString(ctx, argc, argv, 0);
    return JS_NewString(ctx, thinking::edit::Tag(text).c_str());
}

JSValue jsDraftOp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return JS_UNDEFINED;
    const kernel::Json arg = argJson(ctx, argc, argv, 0);
    auto op = parseDraftOp(arg, g_state);
    if (!op) return JS_ThrowTypeError(ctx, "invalid draft op");
    g_state->draftOps.push_back(std::move(*op));
    return JS_UNDEFINED;
}

JSValue jsReadTextFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string path = argString(ctx, argc, argv, 0);
    if (g_state == nullptr) return JS_NULL;
    // 不直接读盘：经 journaled fs.read effect（pure）读取，重放/崩溃恢复使用同一结果。
    const kernel::Json result =
        invokeEffect("fs.read", kernel::objectOf({{"path", kernel::Json(path)}}), "pure");
    if (!result.isObject()) return JS_NULL;
    const kernel::Json *ok = result.find("ok");
    if (ok == nullptr || !ok->isBool() || !ok->asBool()) return JS_NULL;
    const kernel::Json *value = result.find("value");
    const kernel::Json *content =
        value != nullptr && value->isObject() ? value->find("content") : nullptr;
    if (content == nullptr || !content->isString()) return JS_NULL;
    return JS_NewStringLen(ctx, content->asString().data(), content->asString().size());
}

JSValue jsListDir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string path = argString(ctx, argc, argv, 0);
    if (g_state == nullptr) return jsonToJs(ctx, kernel::Json::array());
    // 不直接枚举目录：经 journaled fs.listDir effect（pure）读取。
    const kernel::Json result =
        invokeEffect("fs.listDir", kernel::objectOf({{"path", kernel::Json(path)}}), "pure");
    if (!result.isObject()) return jsonToJs(ctx, kernel::Json::array());
    const kernel::Json *ok = result.find("ok");
    if (ok == nullptr || !ok->isBool() || !ok->asBool()) {
        return jsonToJs(ctx, kernel::Json::array());
    }
    const kernel::Json *value = result.find("value");
    const kernel::Json *entries =
        value != nullptr && value->isObject() ? value->find("entries") : nullptr;
    if (entries == nullptr || !entries->isArray()) {
        return jsonToJs(ctx, kernel::Json::array());
    }
    return jsonToJs(ctx, *entries);
}

JSValue jsDefineExtension(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    JsVal global(ctx, JS_GetGlobalObject(ctx));
    JS_SetPropertyStr(ctx, global.get(), "__thinkingCapturedDefinition", JS_DupValue(ctx, argv[0]));
    return JS_DupValue(ctx, argv[0]);
}

JSValue jsLog(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return JS_UNDEFINED;
    g_state->logs.push_back(
        kernel::objectOf({{"level", kernel::Json(argString(ctx, argc, argv, 0))},
                          {"msg", kernel::Json(argString(ctx, argc, argv, 1))}}));
    return JS_UNDEFINED;
}

void defineFunction(JSContext *ctx, JSValueConst obj, const char *name, JSCFunction *fn,
                    int length) {
    const JSValue function = JS_NewCFunction(ctx, fn, name, length);
    JS_SetPropertyStr(ctx, obj, name, function);
}

void setProp(JSContext *ctx, JSValueConst obj, const char *name, JSValue value) {
    JS_SetPropertyStr(ctx, obj, name, value);
}

int interruptHandler(JSContext *, void *) {
    if (g_state == nullptr) return 0;
    if (g_state->timeoutMs <= 0) return 0;
    if (std::chrono::steady_clock::now() >= g_state->deadline) {
        g_state->timedOut = true;
        return 1;
    }
    return 0;
}

void seedRandom(EvalState *state) {
    const std::string seedText = state->hooks.taskId + ":" + state->hooks.phase;
    const auto digest = kernel::sha256Bytes(seedText);
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        a |= static_cast<std::uint64_t>(digest[i]) << (8U * i);
        b |= static_cast<std::uint64_t>(digest[i + 8]) << (8U * i);
    }
    if (a == 0 && b == 0) a = 1;
    state->randomState0 = a;
    state->randomState1 = b;
}

struct RuntimeGuard {
    JSRuntime *rt = nullptr;
    JSContext *ctx = nullptr;
    ~RuntimeGuard() {
        if (ctx != nullptr) JS_FreeContext(ctx);
        if (rt != nullptr) JS_FreeRuntime(rt);
    }
};

void installContext(EvalState *state) {
    JSContext *ctx = state->ctx;
    JsVal global(ctx, JS_GetGlobalObject(ctx));
    JsVal ctxObj(ctx, JS_NewObject(ctx));
    setProp(ctx, ctxObj.get(), "taskId", JS_NewString(ctx, state->hooks.taskId.c_str()));
    setProp(ctx, ctxObj.get(), "sessionId", JS_NewString(ctx, state->hooks.sessionId.c_str()));
    setProp(ctx, ctxObj.get(), "phase", JS_NewString(ctx, state->hooks.phase.c_str()));
    setProp(ctx, ctxObj.get(), "checkpoint", jsonToJs(ctx, state->hooks.checkpoint));
    setProp(ctx, ctxObj.get(), "session", jsonToJs(ctx, state->hooks.sessionSnapshot));
    defineFunction(ctx, ctxObj.get(), "now", jsNow, 0);
    defineFunction(ctx, ctxObj.get(), "currentSeq", jsCurrentSeq, 0);
    defineFunction(ctx, ctxObj.get(), "random", jsRandom, 0);
    defineFunction(ctx, ctxObj.get(), "sleep", jsSleep, 1);
    defineFunction(ctx, ctxObj.get(), "nextEffectOrdinal", jsNextEffectOrdinal, 1);
    defineFunction(ctx, ctxObj.get(), "effect", jsEffect, 3);
    defineFunction(ctx, ctxObj.get(), "appendEntry", jsAppendEntry, 3);
    defineFunction(ctx, ctxObj.get(), "setDoc", jsSetDoc, 3);
    defineFunction(ctx, ctxObj.get(), "emitSignal", jsEmitSignal, 4);
    defineFunction(ctx, ctxObj.get(), "emit", jsEmit, 2);
    defineFunction(ctx, ctxObj.get(), "log", jsLog, 2);
    defineFunction(ctx, ctxObj.get(), "hash64", jsHash64, 1);
    defineFunction(ctx, ctxObj.get(), "readTextFile", jsReadTextFile, 1);
    defineFunction(ctx, ctxObj.get(), "listDir", jsListDir, 1);
    defineFunction(ctx, ctxObj.get(), "sha256", jsSha256, 1);
    defineFunction(ctx, ctxObj.get(), "tag32", jsTag32, 1);
    defineFunction(ctx, ctxObj.get(), "draftOp", jsDraftOp, 1);
    defineFunction(ctx, ctxObj.get(), "__setTimeout", jsSetTimeout, 3);
    defineFunction(ctx, ctxObj.get(), "__clearTimeout", jsClearTimeout, 1);
    defineFunction(ctx, global.get(), "__engine_effect", jsEngineEffect, 3);
    defineFunction(ctx, global.get(), "defineExtension", jsDefineExtension, 1);
    defineFunction(ctx, global.get(), "__thinkingDefineExtension", jsDefineExtension, 1);
    setProp(ctx, global.get(), "__ctx", JS_DupValue(ctx, ctxObj.get()));
    setProp(ctx, global.get(), "ctx", ctxObj.release());
    setProp(ctx, global.get(), "__config", jsonToJs(ctx, state->hooks.config));
    JS_SetModuleLoaderFunc(JS_GetRuntime(ctx), nullptr, moduleLoader, nullptr);
    const JSValue preludeResult = JS_Eval(ctx, embedded::kPreludeJs, embedded::kPreludeJsSize,
                                          "<prelude>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(preludeResult)) JS_FreeValue(ctx, preludeResult);
}

std::expected<kernel::Json, kernel::Error> evalException(JSContext *ctx, const EvalState &state) {
    if (state.timedOut) return std::unexpected(kernel::Error{"timeout", "js step timed out"});
    if (state.callbackError) return std::unexpected(*state.callbackError);
    const std::string message = errorMessage(ctx);
    if (message.contains("out of memory") || message == "InternalError") {
        return std::unexpected(kernel::Error{"out_of_memory", message});
    }
    return std::unexpected(kernel::Error{"js_error", message});
}

enum class PromiseDriveOutcome { Fulfilled, Rejected, Pending };

std::expected<PromiseDriveOutcome, kernel::Error> drivePromise(JSContext *ctx, JSRuntime *rt,
                                                               JSValueConst promise,
                                                               EvalState *state, bool waitTimers) {
    int iterations = 0;
    for (;;) {
        if (state->timedOut) {
            return std::unexpected(kernel::Error{"timeout", "js step timed out"});
        }
        if (state->hooks.cancelled && state->hooks.cancelled()) {
            return std::unexpected(kernel::Error{"aborted", "aborted"});
        }
        for (;;) {
            JSContext *jobCtx = nullptr;
            const int jobResult = JS_ExecutePendingJob(rt, &jobCtx);
            if (jobResult < 0) {
                return std::unexpected(
                    kernel::Error{"js_error", errorMessage(jobCtx != nullptr ? jobCtx : ctx)});
            }
            if (jobResult == 0) break;
            if (++iterations > 100000) {
                return std::unexpected(
                    kernel::Error{"js_error", "promise microtask limit exceeded"});
            }
            if (state->timedOut) {
                return std::unexpected(kernel::Error{"timeout", "js step timed out"});
            }
        }
        const auto promiseState = JS_PromiseState(ctx, promise);
        if (promiseState == JS_PROMISE_FULFILLED) return PromiseDriveOutcome::Fulfilled;
        if (promiseState == JS_PROMISE_REJECTED) return PromiseDriveOutcome::Rejected;
        if (!waitTimers || state->timers.empty()) return PromiseDriveOutcome::Pending;

        auto earliest = state->timers.begin();
        if (state->virtualTime) {
            for (auto it = state->timers.begin(); it != state->timers.end(); ++it) {
                if (it->virtualMs < earliest->virtualMs) earliest = it;
            }
            state->virtualNow = std::max(state->virtualNow, earliest->virtualMs);
        } else {
            for (auto it = state->timers.begin(); it != state->timers.end(); ++it) {
                if (it->due < earliest->due) earliest = it;
            }
            for (;;) {
                if (state->hooks.cancelled && state->hooks.cancelled()) {
                    return std::unexpected(kernel::Error{"aborted", "aborted"});
                }
                const auto now = std::chrono::steady_clock::now();
                if (state->timeoutMs > 0 && now >= state->deadline) {
                    state->timedOut = true;
                    return std::unexpected(kernel::Error{"timeout", "js step timed out"});
                }
                auto target = earliest->due;
                if (state->timeoutMs > 0 && state->deadline < target) target = state->deadline;
                if (state->hooks.cancelled && target - now > std::chrono::milliseconds(5)) {
                    target = now + std::chrono::milliseconds(5);
                }
                if (target <= now) break;
                std::this_thread::sleep_until(target);
                if (state->hooks.cancelled && state->hooks.cancelled()) {
                    return std::unexpected(kernel::Error{"aborted", "aborted"});
                }
            }
        }

        // 触发所有到期定时器（按注册顺序），并推进虚拟时钟。
        bool firedAny = false;
        for (;;) {
            std::size_t chosen = state->timers.size();
            for (std::size_t i = 0; i < state->timers.size(); ++i) {
                const EvalTimer &timer = state->timers[i];
                const bool due = state->virtualTime ? timer.virtualMs <= state->virtualNow
                                                    : timer.due <= std::chrono::steady_clock::now();
                if (due) {
                    chosen = i;
                    break;
                }
            }
            if (chosen >= state->timers.size()) break;
            EvalTimer timer = std::move(state->timers[chosen]);
            state->timers.erase(state->timers.begin() + static_cast<std::ptrdiff_t>(chosen));
            firedAny = true;
            if (timer.sleep) {
                state->virtualNow += timer.virtualMs;
            } else {
                state->virtualNow = std::max(state->virtualNow, timer.virtualMs);
            }
            std::vector<JSValue> callArgs = std::move(timer.args);
            const JSValue callResult =
                JS_Call(ctx, timer.fn, JS_UNDEFINED, static_cast<int>(callArgs.size()),
                        callArgs.empty() ? nullptr : callArgs.data());
            releaseTimerValues(ctx, timer);
            for (const JSValue arg : callArgs) JS_FreeValue(ctx, arg);
            callArgs.clear();
            if (JS_IsException(callResult)) {
                return std::unexpected(kernel::Error{"js_error", errorMessage(ctx)});
            }
            JS_FreeValue(ctx, callResult);
            if (state->hooks.cancelled && state->hooks.cancelled()) {
                return std::unexpected(kernel::Error{"aborted", "aborted"});
            }
        }
        if (!firedAny) continue;
    }
}

}  // namespace

std::expected<EvalOutput, kernel::Error> evaluateScript(const std::string &source,
                                                        const EvalHooks &hooks,
                                                        const JsLimits &limits, bool wrapAsync) {
    RuntimeGuard guard;
    guard.rt = JS_NewRuntime();
    if (guard.rt == nullptr) {
        return std::unexpected(kernel::Error{"js_error", "cannot create QuickJS runtime"});
    }
    JS_SetMemoryLimit(guard.rt, limits.memoryLimitBytes);
    JS_SetMaxStackSize(guard.rt, effectiveJsStackLimit(limits.stackLimitBytes));
    JSClassID classId = 0;
    JS_NewClassID(guard.rt, &classId);
    JSClassDef classDef{};
    classDef.class_name = "ThinkingRuntime";
    JS_NewClass(guard.rt, classId, &classDef);
    guard.ctx = JS_NewContext(guard.rt);
    if (guard.ctx == nullptr) {
        return std::unexpected(kernel::Error{"js_error", "cannot create QuickJS context"});
    }

    EvalState state;
    state.ctx = guard.ctx;
    state.hooks = hooks;
    state.virtualNow = hooks.nowMs;
    state.virtualTime = virtualTimeMode();
    seedRandom(&state);
    state.timeoutMs = limits.timeoutMs;
    if (limits.timeoutMs > 0) {
        state.deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(limits.timeoutMs);
    }
    EvalState *const previousState = g_state;
    g_state = &state;
    JS_SetInterruptHandler(guard.rt, interruptHandler, nullptr);
    struct StateReset {
        EvalState *previous = nullptr;
        ~StateReset() { g_state = previous; }
    } reset{previousState};

    installContext(&state);

    JSValue evalResult = JS_UNDEFINED;
    if (wrapAsync) {
        const std::string wrapped = "(async () => {\n" + source + "\n})()";
        evalResult =
            JS_Eval(guard.ctx, wrapped.c_str(), wrapped.size(), "<step>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(evalResult))
            return std::unexpected(evalException(guard.ctx, state).error());
        JsVal promise(guard.ctx, evalResult);
        const auto driven = drivePromise(guard.ctx, guard.rt, promise.get(), &state, true);
        if (!driven) return std::unexpected(driven.error());
        if (*driven == PromiseDriveOutcome::Rejected) {
            JsVal reason(guard.ctx, JS_PromiseResult(guard.ctx, promise.get()));
            const auto reasonJson = valueToJson(guard.ctx, reason.get());
            std::string message = "promise rejected";
            const JSValue errMessage = JS_IsObject(reason.get())
                                           ? JS_GetPropertyStr(guard.ctx, reason.get(), "message")
                                           : JS_UNDEFINED;
            if (!JS_IsException(errMessage) && !JS_IsUndefined(errMessage) &&
                !JS_IsNull(errMessage)) {
                const char *text = JS_ToCString(guard.ctx, errMessage);
                if (text != nullptr) {
                    message = text;
                    JS_FreeCString(guard.ctx, text);
                }
            }
            JS_FreeValue(guard.ctx, errMessage);
            if (message == "promise rejected" && reasonJson) {
                if (reasonJson->isString()) {
                    message = reasonJson->asString();
                } else if (reasonJson->isObject()) {
                    const kernel::Json *msg = reasonJson->find("message");
                    if (msg && msg->isString()) message = msg->asString();
                }
            }
            return std::unexpected(kernel::Error{"js_error", message});
        }
        if (*driven != PromiseDriveOutcome::Fulfilled) {
            return std::unexpected(kernel::Error{"js_error", "promise did not settle"});
        }
        JsVal value(guard.ctx, JS_PromiseResult(guard.ctx, promise.get()));
        auto converted = valueToJson(guard.ctx, value.get());
        if (!converted) return std::unexpected(converted.error());
        if (state.callbackError) return std::unexpected(*state.callbackError);
        if (hooks.draftOps != nullptr) *hooks.draftOps = std::move(state.draftOps);
        if (hooks.logs != nullptr) *hooks.logs = std::move(state.logs);
        return EvalOutput{std::move(*converted), state.virtualNow, classId};
    }

    evalResult = JS_Eval(guard.ctx, source.c_str(), source.size(), "<eval>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(evalResult)) return std::unexpected(evalException(guard.ctx, state).error());
    JsVal resultVal(guard.ctx, evalResult);
    auto converted = valueToJson(guard.ctx, resultVal.get());
    if (!converted) return std::unexpected(converted.error());
    if (state.callbackError) return std::unexpected(*state.callbackError);
    if (hooks.draftOps != nullptr) *hooks.draftOps = std::move(state.draftOps);
    if (hooks.logs != nullptr) *hooks.logs = std::move(state.logs);
    return EvalOutput{std::move(*converted), state.virtualNow, classId};
}

std::expected<EvalOutput, kernel::Error> evaluateModule(const std::string &source,
                                                        const EvalHooks &hooks,
                                                        const JsLimits &limits) {
    RuntimeGuard guard;
    guard.rt = JS_NewRuntime();
    if (guard.rt == nullptr) {
        return std::unexpected(kernel::Error{"js_error", "cannot create QuickJS runtime"});
    }
    JS_SetMemoryLimit(guard.rt, limits.memoryLimitBytes);
    JS_SetMaxStackSize(guard.rt, effectiveJsStackLimit(limits.stackLimitBytes));
    JSClassID classId = 0;
    JS_NewClassID(guard.rt, &classId);
    JSClassDef classDef{};
    classDef.class_name = "ThinkingRuntime";
    JS_NewClass(guard.rt, classId, &classDef);
    guard.ctx = JS_NewContext(guard.rt);
    if (guard.ctx == nullptr) {
        return std::unexpected(kernel::Error{"js_error", "cannot create QuickJS context"});
    }
    EvalState state;
    state.ctx = guard.ctx;
    state.hooks = hooks;
    state.virtualNow = hooks.nowMs;
    state.virtualTime = virtualTimeMode();
    seedRandom(&state);
    state.timeoutMs = limits.timeoutMs;
    if (limits.timeoutMs > 0) {
        state.deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(limits.timeoutMs);
    }
    EvalState *const previousState = g_state;
    g_state = &state;
    JS_SetInterruptHandler(guard.rt, interruptHandler, nullptr);
    struct StateReset {
        EvalState *previous = nullptr;
        ~StateReset() { g_state = previous; }
    } reset{previousState};
    installContext(&state);
    JSValue moduleResult =
        JS_Eval(guard.ctx, source.c_str(), source.size(), "<module>", JS_EVAL_TYPE_MODULE);
    if (JS_IsException(moduleResult)) {
        return std::unexpected(evalException(guard.ctx, state).error());
    }
    JsVal promise(guard.ctx, moduleResult);
    auto promiseState = JS_PromiseState(guard.ctx, promise.get());
    int jobGuard = 0;
    for (;;) {
        // 先排空全部可用 microtask（包含模块 eval 后异步 IIFE 的续体）。
        for (;;) {
            JSContext *jobCtx = nullptr;
            const int jobResult = JS_ExecutePendingJob(guard.rt, &jobCtx);
            if (jobResult < 0) {
                return std::unexpected(kernel::Error{
                    "js_error", errorMessage(jobCtx != nullptr ? jobCtx : guard.ctx)});
            }
            if (jobResult == 0) break;
            if (++jobGuard > 100000) {
                return std::unexpected(
                    kernel::Error{"js_error", "module microtask limit exceeded"});
            }
        }
        promiseState = JS_PromiseState(guard.ctx, promise.get());
        if (promiseState == JS_PROMISE_FULFILLED || promiseState == JS_PROMISE_REJECTED) {
            break;
        }
        if (state.timers.empty()) break;
        const auto driven = drivePromise(guard.ctx, guard.rt, promise.get(), &state, true);
        if (!driven) return std::unexpected(driven.error());
        if (*driven == PromiseDriveOutcome::Fulfilled) {
            promiseState = JS_PROMISE_FULFILLED;
            break;
        }
        if (*driven == PromiseDriveOutcome::Rejected) {
            promiseState = JS_PROMISE_REJECTED;
            break;
        }
        if (!state.timers.empty()) continue;
        promiseState = JS_PromiseState(guard.ctx, promise.get());
        if (promiseState == JS_PROMISE_FULFILLED || promiseState == JS_PROMISE_REJECTED) break;
    }
    if (promiseState == JS_PROMISE_REJECTED) {
        JsVal reason(guard.ctx, JS_PromiseResult(guard.ctx, promise.get()));
        const auto reasonJson = valueToJson(guard.ctx, reason.get());
        std::string message = "module rejected";
        if (reasonJson && reasonJson->isString()) message = reasonJson->asString();
        return std::unexpected(kernel::Error{"js_error", message});
    }
    JsVal global(guard.ctx, JS_GetGlobalObject(guard.ctx));
    JsVal moduleValue(guard.ctx, JS_GetPropertyStr(guard.ctx, global.get(), "__moduleResult"));
    auto converted = valueToJson(guard.ctx, moduleValue.get());
    if (!converted) return std::unexpected(converted.error());
    if (state.callbackError) return std::unexpected(*state.callbackError);
    return EvalOutput{std::move(*converted), state.virtualNow, classId};
}

}  // namespace thinking::runtime::js
