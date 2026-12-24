// esbuild 将 `engine:*` 模块解析为与 runtime QuickJS 模块同语义的 JS 实现（IIFE bundle 无 import）。

const RUNTIME = String.raw`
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
  const controller = { signal, abort() { signal._abort(); } };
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
`;

const NET = String.raw`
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
    if (message === "aborted" || message === "AbortError") {
      err.name = "AbortError"; err.code = "aborted";
    }
    throw err;
  }
  const value = r.value || {};
  const headers = {};
  if (value.headers) {
    for (const key of Object.keys(value.headers)) headers[key.toLowerCase()] = value.headers[key];
  }
  return {
    status: value.status === undefined ? 0 : value.status,
    headers,
    body: value.body === undefined ? "" : value.body,
  };
}
`;

const CRYPTO = String.raw`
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
`;

const GRANTED = String.raw`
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
`;

const FS = String.raw`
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
  return (call("fs.read", args, "pure") || {}).content || "";
}
export function readBytes(path) {
  const value = call("fs.readBytes", { path }, "pure") || {};
  return decodeBase64(value.dataBase64);
}
export function write_file(path, content) {
  return (call("fs.write", { path, content }, "idempotent") || {}).bytes;
}
export function file_info(path) { return call("fs.fileInfo", { path }, "pure"); }
export function list_dir(path) { return call("fs.listDir", { path }, "pure"); }
export function create_dir(path) { return call("fs.createDir", { path }, "idempotent"); }
export function remove(path) { call("fs.remove", { path }, "atMostOnce"); }
export function absolute_path(path) { return (call("fs.absolutePath", { path }, "pure") || {}).abs; }
export function exists(path) { return !!(call("fs.exists", { path }, "pure") || {}).exists; }
`;

export function engineShimSource(moduleName: string): string | null {
  if (moduleName === "engine:runtime") return RUNTIME;
  if (moduleName === "engine:net") return NET;
  if (moduleName === "engine:crypto") return CRYPTO;
  if (moduleName === "engine:granted") return GRANTED;
  if (moduleName === "engine:fs") return FS;
  return null;
}
