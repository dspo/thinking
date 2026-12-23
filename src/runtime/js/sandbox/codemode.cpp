#include "runtime/js/sandbox/codemode.h"

#include <quickjs.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/signal/sha256.h"
#include "runtime/js/limits.h"

namespace thinking::runtime::js::sandbox {

namespace {

using kernel::Error;
using kernel::Json;

constexpr std::size_t kCodemodeMemoryLimit = 256U << 20U;
constexpr std::size_t kCodemodeStackLimit = 1U << 20U;
constexpr std::int64_t kCodemodeDefaultTimeoutMs = 600000;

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

struct SandboxState {
    JSContext *ctx = nullptr;
    const CodemodeRequest *request = nullptr;
    std::int64_t virtualNow = 0;
    std::uint64_t randomState0 = 0;
    std::uint64_t randomState1 = 0;
    std::chrono::steady_clock::time_point deadline;
    bool timedOut = false;
    bool cancelled = false;
    std::optional<Error> abortError;
    Json::Array calls;
    std::vector<std::string> logs;
};

thread_local SandboxState *g_sandbox = nullptr;

std::uint64_t nextRandom(SandboxState *state) {
    std::uint64_t x = state->randomState0;
    const std::uint64_t y = state->randomState1;
    state->randomState0 = y;
    x ^= x << 23U;
    state->randomState1 = x ^ y ^ (x >> 17U) ^ (y >> 26U);
    return state->randomState1 + y;
}

double randomDouble(SandboxState *state) {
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

bool abortRequested(SandboxState *state) {
    if (state == nullptr) return false;
    if (state->timedOut || state->cancelled) return true;
    if (state->request != nullptr && state->request->cancelled && state->request->cancelled()) {
        state->cancelled = true;
        return true;
    }
    if (std::chrono::steady_clock::now() >= state->deadline) {
        state->timedOut = true;
        return true;
    }
    return false;
}

std::expected<void, Error> abortErrorFor(SandboxState *state, JSContext *ctx) {
    if (state != nullptr && state->timedOut) {
        return std::unexpected(Error{"timeout", "codemode timed out"});
    }
    if (state != nullptr && state->cancelled) {
        return std::unexpected(Error{"aborted", "codemode cancelled"});
    }
    if (state != nullptr && state->abortError) {
        return std::unexpected(*state->abortError);
    }
    return std::unexpected(Error{"codemode_error", errorMessage(ctx)});
}

std::string argString(JSContext *ctx, int argc, JSValueConst *argv, int index) {
    if (index >= argc) return {};
    const char *text = JS_ToCString(ctx, argv[index]);
    if (text == nullptr) return {};
    std::string result(text);
    JS_FreeCString(ctx, text);
    return result;
}

std::expected<Json, Error> valueToJson(JSContext *ctx, JSValueConst value) {
    JsVal stringified(ctx, JS_JSONStringify(ctx, value, JS_UNDEFINED, JS_UNDEFINED));
    if (JS_IsException(stringified.get())) {
        return std::unexpected(Error{"codemode_error", errorMessage(ctx)});
    }
    if (JS_IsUndefined(stringified.get())) return Json(nullptr);
    size_t len = 0;
    const char *text = JS_ToCStringLen(ctx, &len, stringified.get());
    if (text == nullptr) {
        return std::unexpected(Error{"codemode_error", "cannot stringify js value"});
    }
    std::string body(text, len);
    JS_FreeCString(ctx, text);
    auto parsed = kernel::parseJson(body);
    if (!parsed) {
        return std::unexpected(Error{"codemode_error", "js JSON invalid"});
    }
    return *parsed;
}

Json argJson(JSContext *ctx, int argc, JSValueConst *argv, int index, Json fallback) {
    if (index >= argc) return fallback;
    if (JS_IsUndefined(argv[index]) || JS_IsNull(argv[index])) return fallback;
    auto converted = valueToJson(ctx, argv[index]);
    return converted ? *converted : std::move(fallback);
}

JSValue jsonToJs(JSContext *ctx, const Json &json) {
    const std::string text = kernel::canonical(json);
    return JS_ParseJSON(ctx, text.c_str(), text.size(), "<json>");
}

void defineFunction(JSContext *ctx, JSValueConst obj, const char *name, JSCFunction *fn,
                    int length) {
    const JSValue function = JS_NewCFunction(ctx, fn, name, length);
    JS_SetPropertyStr(ctx, obj, name, function);
}

int interruptHandler(JSContext *, void *) {
    if (g_sandbox == nullptr) return 0;
    return abortRequested(g_sandbox) ? 1 : 0;
}

JSValue jsSandboxNow(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_sandbox == nullptr) return JS_NewInt64(ctx, 0);
    return JS_NewInt64(ctx, g_sandbox->virtualNow);
}

JSValue jsSandboxRandom(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_sandbox == nullptr) return JS_NewFloat64(ctx, 0.0);
    return JS_NewFloat64(ctx, randomDouble(g_sandbox));
}

JSValue jsSandboxToolInfos(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_sandbox == nullptr || g_sandbox->request == nullptr) return JS_NULL;
    return jsonToJs(ctx, g_sandbox->request->toolInfos);
}

JSValue jsSandboxCallTool(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_sandbox == nullptr || g_sandbox->request == nullptr || !g_sandbox->request->callTool) {
        return JS_ThrowInternalError(ctx, "sandbox callTool unavailable");
    }
    if (abortRequested(g_sandbox)) {
        return JS_ThrowInternalError(ctx, g_sandbox->timedOut ? "timeout" : "aborted");
    }
    const std::string name = argString(ctx, argc, argv, 0);
    const Json args = argJson(ctx, argc, argv, 1, Json::object());
    auto result = g_sandbox->request->callTool(name, args);
    if (abortRequested(g_sandbox)) {
        return JS_ThrowInternalError(ctx, g_sandbox->timedOut ? "timeout" : "aborted");
    }
    if (!result) {
        g_sandbox->abortError = result.error();
        return JS_ThrowInternalError(ctx, "%s", result.error().message.c_str());
    }
    const Json &value = *result;
    bool isError = false;
    bool uncertain = false;
    if (const Json *flag = value.find("isError"); flag != nullptr && flag->isBool()) {
        isError = flag->asBool();
    }
    if (const Json *details = value.find("details"); details != nullptr && details->isObject()) {
        if (const Json *uncertainArg = details->find("uncertain");
            uncertainArg != nullptr && uncertainArg->isBool()) {
            uncertain = uncertainArg->asBool();
        }
    }
    std::string status = isError ? "error" : "ok";
    if (uncertain) status = "uncertain";
    g_sandbox->calls.emplace_back(kernel::objectOf(
        {{"name", Json(name)},
         {"argsDigest", Json(kernel::sha256Hex(kernel::canonical(args)).substr(0, 16))},
         {"status", Json(status)}}));
    return jsonToJs(ctx, value);
}

JSValue jsSandboxLoad(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_sandbox == nullptr || g_sandbox->request == nullptr || !g_sandbox->request->load) {
        return JS_NULL;
    }
    const std::string key = argString(ctx, argc, argv, 0);
    return jsonToJs(ctx, g_sandbox->request->load(key));
}

JSValue jsSandboxStore(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (g_sandbox == nullptr || g_sandbox->request == nullptr || !g_sandbox->request->store) {
        return JS_FALSE;
    }
    const std::string key = argString(ctx, argc, argv, 0);
    const Json value = argJson(ctx, argc, argv, 1, Json(nullptr));
    g_sandbox->request->store(key, value);
    return JS_TRUE;
}

JSValue jsSandboxLog(JSContext *, JSValueConst, int argc, JSValueConst *argv) {
    if (g_sandbox == nullptr) return JS_UNDEFINED;
    g_sandbox->logs.push_back(argString(g_sandbox->ctx, argc, argv, 0));
    return JS_UNDEFINED;
}

void installSandbox(JSContext *ctx) {
    JsVal global(ctx, JS_GetGlobalObject(ctx));
    JsVal sandbox(ctx, JS_NewObject(ctx));
    defineFunction(ctx, sandbox.get(), "now", jsSandboxNow, 0);
    defineFunction(ctx, sandbox.get(), "random", jsSandboxRandom, 0);
    defineFunction(ctx, sandbox.get(), "toolInfos", jsSandboxToolInfos, 0);
    defineFunction(ctx, sandbox.get(), "callTool", jsSandboxCallTool, 2);
    defineFunction(ctx, sandbox.get(), "load", jsSandboxLoad, 1);
    defineFunction(ctx, sandbox.get(), "store", jsSandboxStore, 2);
    defineFunction(ctx, sandbox.get(), "log", jsSandboxLog, 1);
    JS_SetPropertyStr(ctx, global.get(), "__sandbox", sandbox.release());
}

struct RuntimeGuard {
    JSRuntime *rt = nullptr;
    JSContext *ctx = nullptr;
    ~RuntimeGuard() {
        if (ctx != nullptr) JS_FreeContext(ctx);
        if (rt != nullptr) JS_FreeRuntime(rt);
    }
};

struct SandboxReset {
    SandboxState *previous = nullptr;
    ~SandboxReset() { g_sandbox = previous; }
};

}  // namespace

std::expected<CodemodeResult, Error> runCodemode(const CodemodeRequest &request) {
    RuntimeGuard guard;
    guard.rt = JS_NewRuntime();
    if (guard.rt == nullptr) {
        return std::unexpected(Error{"codemode_error", "cannot create QuickJS runtime"});
    }
    JS_SetMemoryLimit(guard.rt, kCodemodeMemoryLimit);
    JS_SetMaxStackSize(guard.rt, effectiveJsStackLimit(kCodemodeStackLimit));
    guard.ctx = JS_NewContext(guard.rt);
    if (guard.ctx == nullptr) {
        return std::unexpected(Error{"codemode_error", "cannot create QuickJS context"});
    }

    SandboxState state;
    state.ctx = guard.ctx;
    state.request = &request;
    state.virtualNow = request.nowMs;
    const auto digest =
        kernel::sha256Bytes(request.seed.empty() ? std::string("codemode") : request.seed);
    for (std::size_t i = 0; i < 8; ++i) {
        state.randomState0 |= static_cast<std::uint64_t>(digest[i]) << (8U * i);
        state.randomState1 |= static_cast<std::uint64_t>(digest[i + 8]) << (8U * i);
    }
    if (state.randomState0 == 0 && state.randomState1 == 0) state.randomState0 = 1;
    const std::int64_t timeoutMs = request.timeoutMs > 0
                                       ? std::min(request.timeoutMs, kCodemodeDefaultTimeoutMs)
                                       : kCodemodeDefaultTimeoutMs;
    state.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    SandboxReset reset{g_sandbox};
    g_sandbox = &state;
    JS_SetInterruptHandler(guard.rt, interruptHandler, nullptr);
    installSandbox(guard.ctx);

    auto prelude = kernel::readWholeFile(THINKING_SANDBOX_PRELUDE_FILE);
    if (!prelude) {
        return std::unexpected(Error{"codemode_error", "sandbox prelude missing"});
    }
    JSValue preludeValue = JS_Eval(guard.ctx, prelude->c_str(), prelude->size(),
                                   "<sandbox-prelude>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(preludeValue)) {
        return std::unexpected(abortErrorFor(&state, guard.ctx).error());
    }
    JS_FreeValue(guard.ctx, preludeValue);

    std::string wrapped;
    wrapped.reserve(request.script.size() + 128);
    wrapped += "(async () => {\nconst __sandboxResult = await (async () => {\n";
    wrapped += request.script;
    wrapped += "\n})();\nreturn globalThis.__sandboxFinish(__sandboxResult);\n})()";
    JSValue evalResult =
        JS_Eval(guard.ctx, wrapped.c_str(), wrapped.size(), "<codemode>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(evalResult)) {
        return std::unexpected(abortErrorFor(&state, guard.ctx).error());
    }
    JsVal promise(guard.ctx, evalResult);
    JSValue const promiseValue = promise.get();
    auto promiseState = JS_PromiseState(guard.ctx, promiseValue);
    int jobGuard = 0;
    while (promiseState == JS_PROMISE_PENDING && jobGuard++ < 100000) {
        JSContext *jobCtx = nullptr;
        const int jobResult = JS_ExecutePendingJob(guard.rt, &jobCtx);
        if (jobResult < 0) {
            return std::unexpected(
                abortErrorFor(&state, jobCtx != nullptr ? jobCtx : guard.ctx).error());
        }
        if (jobResult == 0) break;
        if (abortRequested(&state)) {
            return std::unexpected(abortErrorFor(&state, guard.ctx).error());
        }
        promiseState = JS_PromiseState(guard.ctx, promiseValue);
    }
    if (abortRequested(&state)) {
        return std::unexpected(abortErrorFor(&state, guard.ctx).error());
    }
    if (state.abortError) return std::unexpected(*state.abortError);
    if (promiseState == JS_PROMISE_REJECTED) {
        JsVal reason(guard.ctx, JS_PromiseResult(guard.ctx, promiseValue));
        auto reasonJson = valueToJson(guard.ctx, reason.get());
        std::string message = "codemode script rejected";
        if (reasonJson && reasonJson->isString()) {
            message = reasonJson->asString();
        } else if (reasonJson && reasonJson->isObject()) {
            const Json *msg = reasonJson->find("message");
            if (msg != nullptr && msg->isString()) message = msg->asString();
        }
        return std::unexpected(Error{"codemode_error", message});
    }
    if (promiseState != JS_PROMISE_FULFILLED) {
        return std::unexpected(Error{"codemode_error", "codemode script did not settle"});
    }
    JsVal value(guard.ctx, JS_PromiseResult(guard.ctx, promiseValue));
    auto converted = valueToJson(guard.ctx, value.get());
    if (!converted) return std::unexpected(converted.error());

    CodemodeResult result;
    result.output = std::move(*converted);
    result.calls = Json(std::move(state.calls));
    result.logs = std::move(state.logs);
    return result;
}

}  // namespace thinking::runtime::js::sandbox
