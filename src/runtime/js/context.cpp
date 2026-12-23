#include "runtime/js/context.h"

#include <quickjs.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/signal/sha256.h"
#include "runtime/js/modules/modules.h"
#include "runtime/textfile/hashline.h"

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

struct EvalState {
    JSContext *ctx = nullptr;
    EvalHooks hooks;
    std::int64_t virtualNow = 0;
    std::uint64_t randomState0 = 0;
    std::uint64_t randomState1 = 0;
    std::chrono::steady_clock::time_point deadline;
    std::int64_t timeoutMs = 0;
    bool timedOut = false;
    std::optional<kernel::Error> callbackError;
    std::vector<kernel::Op> draftOps;
    std::vector<kernel::Json> logs;
};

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

JSValue jsRandom(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_state == nullptr) return JS_NewFloat64(ctx, 0.0);
    return JS_NewFloat64(ctx, randomDouble(g_state));
}

JSValue jsSleep(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr) return makeResolvedPromise(ctx, JS_UNDEFINED);
    std::int64_t ms = 0;
    if (argc > 0) JS_ToInt64(ctx, &ms, argv[0]);
    if (ms > 0) g_state->virtualNow += ms;
    return makeResolvedPromise(ctx, JS_UNDEFINED);
}

JSValue jsSetTimeout(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_state == nullptr || argc == 0 || !JS_IsFunction(ctx, argv[0])) {
        return JS_NewInt32(ctx, 0);
    }
    std::int64_t ms = 0;
    if (argc > 1) JS_ToInt64(ctx, &ms, argv[1]);
    if (ms > 0) g_state->virtualNow += ms;
    const JSValue callResult = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, nullptr);
    if (JS_IsException(callResult)) return JS_EXCEPTION;
    JS_FreeValue(ctx, callResult);
    return JS_NewInt32(ctx, 1);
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
    const kernel::Json obj =
        kernel::objectOf({{"op", kernel::Json("entry")},
                          {"kind", kernel::Json("custom")},
                          {"body", kernel::objectOf({{"customType", kernel::Json("event:" + type)},
                                                     {"data", argJson(ctx, argc, argv, 1)}})}});
    auto op = parseDraftOp(obj, g_state);
    if (!op) return JS_ThrowTypeError(ctx, "invalid event draft");
    g_state->draftOps.push_back(std::move(*op));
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
    auto content = kernel::readWholeFile(path);
    if (!content) return JS_NULL;
    return JS_NewStringLen(ctx, content->data(), content->size());
}

JSValue jsListDir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string path = argString(ctx, argc, argv, 0);
    std::vector<kernel::Json> entries;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(path, ec);
         it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) break;
        const std::string name = it->path().filename().string();
        std::error_code infoEc;
        const bool isDir = it->is_directory(infoEc);
        std::uintmax_t size = 0;
        if (!isDir) {
            size = std::filesystem::file_size(it->path(), infoEc);
            if (infoEc) size = 0;
        }
        entries.push_back(
            kernel::objectOf({{"name", kernel::Json(name)},
                              {"isDir", kernel::Json(isDir)},
                              {"size", kernel::Json(static_cast<std::int64_t>(size))}}));
    }
    std::ranges::sort(entries, [](const kernel::Json &a, const kernel::Json &b) {
        return a.find("name")->asString() < b.find("name")->asString();
    });
    return jsonToJs(ctx, kernel::Json(std::move(entries)));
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
    defineFunction(ctx, ctxObj.get(), "random", jsRandom, 0);
    defineFunction(ctx, ctxObj.get(), "sleep", jsSleep, 1);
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
    defineFunction(ctx, global.get(), "__engine_effect", jsEngineEffect, 3);
    defineFunction(ctx, global.get(), "defineExtension", jsDefineExtension, 1);
    defineFunction(ctx, global.get(), "__thinkingDefineExtension", jsDefineExtension, 1);
    setProp(ctx, global.get(), "__ctx", JS_DupValue(ctx, ctxObj.get()));
    setProp(ctx, global.get(), "ctx", ctxObj.release());
    setProp(ctx, global.get(), "__config", jsonToJs(ctx, state->hooks.config));
    JS_SetModuleLoaderFunc(JS_GetRuntime(ctx), nullptr, moduleLoader, nullptr);
    auto prelude = kernel::readWholeFile(THINKING_PRELUDE_FILE);
    if (prelude) {
        const JSValue result =
            JS_Eval(ctx, prelude->data(), prelude->size(), "<prelude>", JS_EVAL_TYPE_GLOBAL);
        if (!JS_IsException(result)) JS_FreeValue(ctx, result);
    }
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
        auto promiseState = JS_PromiseState(guard.ctx, promise.get());
        int guardCounter = 0;
        while (promiseState == JS_PROMISE_PENDING && guardCounter++ < 10000) {
            JSContext *jobCtx = nullptr;
            const int jobResult = JS_ExecutePendingJob(guard.rt, &jobCtx);
            if (jobResult < 0) {
                return std::unexpected(kernel::Error{
                    "js_error", errorMessage(jobCtx != nullptr ? jobCtx : guard.ctx)});
            }
            if (jobResult == 0) break;
            promiseState = JS_PromiseState(guard.ctx, promise.get());
        }
        if (promiseState == JS_PROMISE_REJECTED) {
            JsVal reason(guard.ctx, JS_PromiseResult(guard.ctx, promise.get()));
            const auto reasonJson = valueToJson(guard.ctx, reason.get());
            std::string message = "promise rejected";
            if (reasonJson && reasonJson->isString()) {
                message = reasonJson->asString();
            } else if (reasonJson && reasonJson->isObject()) {
                const kernel::Json *msg = reasonJson->find("message");
                if (msg && msg->isString()) message = msg->asString();
            }
            return std::unexpected(kernel::Error{"js_error", message});
        }
        if (promiseState != JS_PROMISE_FULFILLED) {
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
    while ((promiseState == JS_PROMISE_PENDING || JS_IsJobPending(guard.rt)) &&
           jobGuard++ < 10000) {
        JSContext *jobCtx = nullptr;
        const int jobResult = JS_ExecutePendingJob(guard.rt, &jobCtx);
        if (jobResult < 0) {
            return std::unexpected(
                kernel::Error{"js_error", errorMessage(jobCtx != nullptr ? jobCtx : guard.ctx)});
        }
        if (jobResult == 0 && promiseState == JS_PROMISE_PENDING) break;
        promiseState = JS_PromiseState(guard.ctx, promise.get());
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
