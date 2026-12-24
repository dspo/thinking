#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "kernel/common/json.h"
#include "kernel/signal/sha256.h"
#include "runtime/js/pool.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::js::JsPool;
using thinking::runtime::js::JsStepCallbacks;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

struct EffectCall {
    std::string kind;
    Json args;
    std::string cls;
};

static JsStepCallbacks makeCallbacks(std::vector<EffectCall> &calls, bool failNet = false) {
    JsStepCallbacks callbacks;
    callbacks.effect = [&calls, failNet](const std::string &kind, const Json &args,
                                         const std::string &cls) {
        calls.push_back(EffectCall{kind, args, cls});
        if (kind == "net.fetch") {
            const Json *url = args.find("url");
            if (failNet || (url && url->isString() && url->asString().contains("/fail"))) {
                return objectOf({{"ok", Json(false)}, {"error", Json("connection_refused")}});
            }
            return objectOf(
                {{"ok", Json(true)},
                 {"value",
                  objectOf({{"status", Json(201)},
                            {"headers", objectOf({{"Content-Type", Json("application/json")},
                                                  {"X-Test", Json("yes")}})},
                            {"body", Json("response-body")}})}});
        }
        if (kind == "crypto.sha256") {
            const Json *text = args.find("text");
            return objectOf(
                {{"ok", Json(true)},
                 {"value",
                  objectOf({{"hex", Json(thinking::kernel::sha256Hex(
                                        text && text->isString() ? text->asString() : ""))}})}});
        }
        if (kind == "crypto.randomBytes") {
            return objectOf(
                {{"ok", Json(true)}, {"value", objectOf({{"base64", Json("AQIDBA==")}})}});
        }
        if (kind == "granted.read") {
            return objectOf(
                {{"ok", Json(true)}, {"value", objectOf({{"content", Json("granted-content")}})}});
        }
        if (kind == "granted.readStore") {
            return objectOf(
                {{"ok", Json(true)}, {"value", objectOf({{"value", Json("stored-value")}})}});
        }
        if (kind == "fs.read") {
            return objectOf(
                {{"ok", Json(true)}, {"value", objectOf({{"content", Json("line1\nline2")}})}});
        }
        if (kind == "fs.readBytes") {
            return objectOf(
                {{"ok", Json(true)}, {"value", objectOf({{"dataBase64", Json("AQID")}})}});
        }
        if (kind == "fs.write") {
            return objectOf({{"ok", Json(true)}, {"value", objectOf({{"bytes", Json(4)}})}});
        }
        if (kind == "fs.fileInfo") {
            return objectOf({{"ok", Json(true)},
                             {"value", objectOf({{"size", Json(12)}, {"isFile", Json(true)}})}});
        }
        if (kind == "fs.listDir") {
            return objectOf(
                {{"ok", Json(true)},
                 {"value", objectOf({{"entries", thinking::kernel::arrayOf({Json("a")})}})}});
        }
        if (kind == "fs.absolutePath") {
            return objectOf(
                {{"ok", Json(true)}, {"value", objectOf({{"abs", Json("/abs/path")}})}});
        }
        if (kind == "fs.exists") {
            return objectOf({{"ok", Json(true)}, {"value", objectOf({{"exists", Json(true)}})}});
        }
        return objectOf({{"ok", Json(true)}, {"value", Json::object()}});
    };
    return callbacks;
}

static std::string assignment(const std::string &module) {
    return module + "\n" +
           "import * as net from 'engine:net';\n"
           "globalThis.__moduleResult = 1;\n";
}

static void testRuntimeModule() {
    JsPool pool;
    std::vector<EffectCall> calls;
    auto callbacks = makeCallbacks(calls);
    const std::string source = R"JS(
import * as rt from 'engine:runtime';
import * as net from 'engine:net';
const t0 = rt.now();
let fired = 0;
const timer = rt.setTimeout(() => { fired += 1; }, 25);
const cleared = rt.clearTimeout(timer);
rt.emit('event-a', {n: 1});
rt.log('info', 'hello');
rt.print('printed');
const ctrl = rt.createAbortController();
let listenerCalls = 0;
ctrl.signal.addEventListener('abort', () => { listenerCalls += 1; });
const abortedBefore = ctrl.signal.aborted;
let thrownName = '';
try { ctrl.signal.throwIfAborted(); } catch (e) { thrownName = e.name; }
ctrl.abort();
ctrl.abort();
let thrownAfter = '';
try { ctrl.signal.throwIfAborted(); } catch (e) { thrownAfter = e.name + ':' + e.code; }
globalThis.__moduleResult = {
  t0, now: rt.now(), fired, cleared, abortedBefore, listenerCalls, thrownName, thrownAfter,
  shape: [typeof ctrl.signal.aborted, typeof ctrl.signal.throwIfAborted,
          typeof ctrl.signal.addEventListener, typeof ctrl.abort],
  frozen: Object.isFrozen(rt),
  extensible: Object.isExtensible(rt),
  assignThrew: (() => { try { rt.now = null; return false; } catch (e) { return true; } })()
};
)JS";
    auto result = pool.evalModule(source, callbacks, 500);
    check(result.has_value(), "engine.runtime.module_eval");
    if (!result) {
        std::printf("runtime module error: %s: %s\n", result.error().code.c_str(),
                    result.error().message.c_str());
        return;
    }
    check(result->find("t0")->asInt() == 500, "engine.runtime.now");
    check(result->find("now")->asInt() == 500, "engine.runtime.setTimeout_cleared_no_advance");
    check(result->find("fired")->asInt() == 0, "engine.runtime.setTimeout_cleared_not_fired");
    check(result->find("cleared")->asBool(), "engine.runtime.clearTimeout");
    check(!result->find("abortedBefore")->asBool(), "engine.runtime.signal_initially_false");
    check(result->find("listenerCalls")->asInt() == 1, "engine.runtime.abort_listener_once");
    check(result->find("thrownName")->asString().empty(), "engine.runtime.throwIfAborted_ok");
    check(result->find("thrownAfter")->asString() == "AbortError:aborted",
          "engine.runtime.throwIfAborted_after_abort");
    check(result->find("shape")->asArray().size() == 4 && !result->find("extensible")->asBool() &&
              result->find("assignThrew")->asBool(),
          "engine.runtime.signal_shape_and_frozen_namespace");
    (void)assignment("");

    // Step signal abort propagates to controller and cancels net.fetch without effect.
    const std::string abortSource = R"JS(
import * as rt from 'engine:runtime';
import * as net from 'engine:net';
const ctrl = rt.createAbortController();
const stepSignal = ctrl.signal;
let rejectedName = '';
(async () => {
  __thinkingAbortStep();
  try {
    await net.fetch({url: 'https://example.invalid/cancel', signal: stepSignal});
  } catch (e) {
    rejectedName = e.name + ':' + e.code;
  }
  globalThis.__moduleResult = {stepAborted: stepSignal.aborted, rejectedName};
})();
)JS";
    calls.clear();
    auto abortResult = pool.evalModule(abortSource, callbacks, 0);
    check(abortResult.has_value(), "engine.runtime.abort_step_eval");
    if (abortResult) {
        check(abortResult->find("stepAborted")->asBool(), "engine.runtime.step_signal_propagates");
        check(abortResult->find("rejectedName")->asString() == "AbortError:aborted",
              "engine.runtime.aborted_fetch_rejects");
        check(calls.empty(), "engine.runtime.aborted_fetch_no_effect");
    }
}

static void testCryptoGrantedFsModules() {
    JsPool pool;
    std::vector<EffectCall> calls;
    auto callbacks = makeCallbacks(calls);
    const std::string source = R"JS(
import * as crypto from 'engine:crypto';
import * as granted from 'engine:granted';
import * as fs from 'engine:fs';
const digest = crypto.sha256('abc');
const bytes = crypto.randomBytes(4);
const fileContent = granted.read('/granted/file.txt');
granted.write('/granted/file.txt', 'new-content');
const stored = granted.readStore('opencode', 'provider-key');
granted.writeStore('opencode', 'provider-key', '{}');
const content = fs.read_file('/tmp/a.txt', 2, 3);
const raw = fs.readBytes('/tmp/a.bin');
const written = fs.write_file('/tmp/b.txt', 'data');
const info = fs.file_info('/tmp/a.txt');
const listed = fs.list_dir('/tmp');
fs.create_dir('/tmp/newdir');
fs.remove('/tmp/old');
const absolute = fs.absolute_path('rel/x');
const exists = fs.exists('/tmp/a.txt');
globalThis.__moduleResult = {
  digest, bytes: Array.from(bytes), fileContent, stored,
  content, raw: Array.from(raw), written, info, listed, absolute, exists
};
)JS";
    auto result = pool.evalModule(source, callbacks, 0);
    check(result.has_value(), "engine.modules.fs_crypto_granted_eval");
    if (!result) {
        std::printf("modules error: %s: %s\n", result.error().code.c_str(),
                    result.error().message.c_str());
        return;
    }
    check(result->find("digest")->asString() ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "engine.crypto.sha256");
    const auto &bytes = result->find("bytes")->asArray();
    check(bytes.size() == 4 && bytes[0].asInt() == 1 && bytes[1].asInt() == 2 &&
              bytes[2].asInt() == 3 && bytes[3].asInt() == 4,
          "engine.crypto.random_bytes");
    check(result->find("fileContent")->asString() == "granted-content", "engine.granted.read");
    check(result->find("stored")->asString() == "stored-value", "engine.granted.read_store");
    check(result->find("content")->asString() == "line1\nline2", "engine.fs.read_file");
    const auto &raw = result->find("raw")->asArray();
    check(raw.size() == 3 && raw[0].asInt() == 1 && raw[1].asInt() == 2 && raw[2].asInt() == 3,
          "engine.fs.read_bytes");
    check(result->find("written")->asInt() == 4, "engine.fs.write_file");
    check(result->find("info")->find("size")->asInt() == 12, "engine.fs.file_info");
    check(result->find("listed")->find("entries")->asArray()[0].asString() == "a",
          "engine.fs.list_dir");
    check(result->find("absolute")->asString() == "/abs/path", "engine.fs.absolute_path");
    check(result->find("exists")->asBool(), "engine.fs.exists");

    const auto expected = std::vector<std::pair<std::string, std::string>>{
        {"crypto.sha256", "pure"},     {"crypto.randomBytes", "pure"},
        {"granted.read", "pure"},      {"granted.write", "idempotent"},
        {"granted.readStore", "pure"}, {"granted.writeStore", "idempotent"},
        {"fs.read", "pure"},           {"fs.readBytes", "pure"},
        {"fs.write", "idempotent"},    {"fs.fileInfo", "pure"},
        {"fs.listDir", "pure"},        {"fs.createDir", "idempotent"},
        {"fs.remove", "atMostOnce"},   {"fs.absolutePath", "pure"},
        {"fs.exists", "pure"}};
    check(calls.size() == expected.size(), "engine.modules.effect_call_count");
    bool orderOk = calls.size() == expected.size();
    for (std::size_t i = 0; i < calls.size() && i < expected.size(); ++i) {
        if (calls[i].kind != expected[i].first || calls[i].cls != expected[i].second) {
            orderOk = false;
            std::printf("DEBUG effect[%zu] %s/%s\n", i, calls[i].kind.c_str(),
                        calls[i].cls.c_str());
        }
    }
    check(orderOk, "engine.modules.effect_kinds_and_classes");
    if (!calls.empty()) {
        check(calls[0].args.find("text")->asString() == "abc", "engine.crypto.sha256_args");
        check(calls[1].args.find("n")->asInt() == 4, "engine.crypto.random_bytes_args");
        check(calls[3].args.find("path")->asString() == "/granted/file.txt" &&
                  calls[3].args.find("content")->asString() == "new-content",
              "engine.granted.write_args");
        check(calls[5].args.find("name")->asString() == "opencode" &&
                  calls[5].args.find("key")->asString() == "provider-key" &&
                  calls[5].args.find("value")->asString() == "{}",
              "engine.granted.write_store_args");
        check(
            calls[6].args.find("offset")->asInt() == 2 && calls[6].args.find("limit")->asInt() == 3,
            "engine.fs.read_slice_args");
    }
}

static void testNetModule() {
    JsPool pool;
    std::vector<EffectCall> calls;
    auto callbacks = makeCallbacks(calls);
    const std::string source = R"JS(
import * as net from 'engine:net';
(async () => {
  const getRes = await net.fetch({url: 'https://example.invalid/a', headers: ['X-A: 1']});
  const headRes = await net.fetch({url: 'https://example.invalid/b', method: 'HEAD'});
  const postRes = await net.fetch({url: 'https://example.invalid/c', method: 'POST', body: 'x'});
  let errMsg = '';
  try {
    await net.fetch({url: 'https://example.invalid/fail', method: 'GET'});
  } catch (e) {
    errMsg = e.message;
  }
  globalThis.__moduleResult = {getRes, headRes, postRes, errMsg};
})();
)JS";
    auto result = pool.evalModule(source, callbacks, 0);
    check(result.has_value(), "engine.net.eval");
    if (!result) {
        std::printf("net error: %s: %s\n", result.error().code.c_str(),
                    result.error().message.c_str());
        return;
    }
    const auto &getRes = *result->find("getRes");
    check(
        getRes.find("status")->asInt() == 201 && getRes.find("body")->asString() == "response-body",
        "engine.net.fetch_response");
    check(getRes.find("headers")->find("content-type") &&
              getRes.find("headers")->find("content-type")->asString() == "application/json" &&
              getRes.find("headers")->find("x-test") &&
              !getRes.find("headers")->find("Content-Type"),
          "engine.net.headers_lowercase");
    check(result->find("errMsg")->asString() == "connection_refused",
          "engine.net.transport_error_rejected");
    check(calls.size() == 4, "engine.net.fetch_effect_count");
    if (calls.size() == 4) {
        check(calls[0].kind == "net.fetch" && calls[0].cls == "idempotent" &&
                  calls[0].args.find("method")->asString() == "GET",
              "engine.net.get_idempotent");
        check(calls[1].cls == "idempotent" && calls[1].args.find("method")->asString() == "HEAD",
              "engine.net.head_idempotent");
        check(calls[2].cls == "atMostOnce" && calls[2].args.find("method")->asString() == "POST" &&
                  calls[2].args.find("body")->asString() == "x",
              "engine.net.post_at_most_once");
        check(calls[3].kind == "net.fetch", "engine.net.error_call_recorded");
    }
}

static void testImportsRestrictedAndIsolation() {
    JsPool pool;
    auto bad = pool.evalModule("import * as fs from 'node:fs'; globalThis.__moduleResult = 1;");
    check(!bad.has_value() && bad.error().code == "js_error", "engine.import.node_fs_rejected");
    if (!bad.has_value()) {
        check(bad.error().message.contains("not allowed") || bad.error().message.contains("module"),
              "engine.import.rejection_message");
    }
    auto relative = pool.evalModule("import {x} from './local.js'; globalThis.__moduleResult = 1;");
    check(!relative.has_value(), "engine.import.relative_rejected");
    auto unknown =
        pool.evalModule("import * as x from 'engine:unknown'; globalThis.__moduleResult = 1;");
    check(!unknown.has_value(), "engine.import.unknown_engine_rejected");
    auto good = pool.evalModule(
        "import * as rt from 'engine:runtime';\n"
        "globalThis.__moduleResult = {hasNow: typeof rt.now === 'function', now: rt.now()};\n",
        JsStepCallbacks{}, 1234);
    check(good.has_value() && good->find("hasNow")->asBool() && good->find("now")->asInt() == 1234,
          "engine.import.allowed_engine_module");
    auto second = pool.evalModule("globalThis.__moduleResult = typeof globalThis.__moduleResult;",
                                  JsStepCallbacks{}, 0);
    check(second.has_value() && second->asString() == "undefined",
          "engine.import.fresh_context_per_eval");
    auto stats = pool.stats();
    check(stats.runtimesCreated == stats.runtimesDisposed &&
              stats.contextsCreated == stats.contextsDisposed,
          "engine.modules.contexts_disposed");
}

int main() {
    testRuntimeModule();
    testCryptoGrantedFsModules();
    testNetModule();
    testImportsRestrictedAndIsolation();
    return g_fail == 0 ? 0 : 1;
}
