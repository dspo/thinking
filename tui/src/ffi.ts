// C ABI 加载与封装（bun:ffi，单进程内直接加载 libthinking_c）。
import { existsSync } from "node:fs";
import { join, resolve } from "node:path";
import { CString, dlopen, FFIType } from "bun:ffi";

export interface ApiError {
  code: string;
  message: string;
}

export interface SubmitResponse {
  id: number;
  ok: boolean;
  result?: Record<string, unknown>;
  error?: ApiError;
}

export interface HostEvent {
  type: string;
  session?: string;
  view?: string;
  [key: string]: unknown;
}

export interface HostClient {
  submit(envelope: Record<string, unknown>): SubmitResponse;
  poll(maxEvents?: number, timeoutMs?: number): HostEvent[];
  query(query: Record<string, unknown>): Record<string, unknown>;
  close(): void;
}

const LIB_NAMES = ["libthinking_c.dylib", "libthinking_c.so", "thinking_c.dll", "libthinking_c.dll"];

export function findThinkingLibrary(explicit?: string): string | null {
  const candidates: string[] = [];
  if (explicit !== undefined && explicit !== "") candidates.push(resolve(explicit));
  const env = process.env.THINKING_LIB;
  if (env !== undefined && env !== "") candidates.push(resolve(env));
  const roots = [
    join(import.meta.dir, "..", ".."),
    process.cwd(),
    join(import.meta.dir, "..", "..", ".."),
  ];
  for (const root of roots) {
    for (const sub of ["build", "build-release", "dist", "lib", "."]) {
      for (const name of LIB_NAMES) candidates.push(join(root, sub, name));
    }
  }
  for (const candidate of candidates) {
    if (existsSync(candidate)) return candidate;
  }
  return null;
}

const symbols = {
  thinking_version: { args: [], returns: FFIType.ptr },
  thinking_free: { args: [FFIType.ptr], returns: FFIType.void },
  thinking_host_new: {
    args: [FFIType.cstring, FFIType.ptr, FFIType.ptr],
    returns: FFIType.int32_t,
  },
  thinking_host_free: { args: [FFIType.ptr], returns: FFIType.void },
  thinking_host_submit: {
    args: [FFIType.ptr, FFIType.cstring, FFIType.ptr, FFIType.ptr],
    returns: FFIType.int32_t,
  },
  thinking_host_poll: {
    args: [FFIType.ptr, FFIType.int32_t, FFIType.int32_t, FFIType.ptr, FFIType.ptr],
    returns: FFIType.int32_t,
  },
  thinking_host_query: {
    args: [FFIType.ptr, FFIType.cstring, FFIType.ptr, FFIType.ptr],
    returns: FFIType.int32_t,
  },
} as const;

type Library = ReturnType<typeof dlopen<typeof symbols>>;

let cachedLibrary: Library | null = null;
let cachedPath = "";

function openLibrary(explicit?: string): Library {
  const path = findThinkingLibrary(explicit);
  if (path === null) throw new Error("libthinking_c not found (set THINKING_LIB or build thinking_c)");
  if (cachedLibrary !== null && cachedPath === path) return cachedLibrary;
  cachedLibrary = dlopen(path, symbols);
  cachedPath = path;
  return cachedLibrary;
}

export function thinkingVersion(explicit?: string): string {
  const lib = openLibrary(explicit);
  const ptr = lib.symbols.thinking_version();
  return new CString(ptr);
}

const outHolder = new BigUint64Array(1);
const errHolder = new BigUint64Array(1);

function resetHolders(): void {
  outHolder[0] = 0n;
  errHolder[0] = 0n;
}

function takeHolder(lib: Library, holder: BigUint64Array): string {
  const address = holder[0];
  if (address === 0n) return "";
  const text = new CString(address);
  lib.symbols.thinking_free(address);
  holder[0] = 0n;
  return text;
}

export class CapiClient implements HostClient {
  private lib: Library;
  private handle: bigint;

  constructor(options: Record<string, unknown>, explicitLib?: string) {
    this.lib = openLibrary(explicitLib);
    resetHolders();
    const rc = this.lib.symbols.thinking_host_new(
      JSON.stringify(options),
      outHolder,
      errHolder,
    );
    if (rc !== 0) {
      const message = takeHolder(this.lib, errHolder) || "thinking_host_new failed";
      throw new Error(message);
    }
    this.handle = outHolder[0];
    outHolder[0] = 0n;
    if (this.handle === 0n) throw new Error("thinking_host_new returned null host");
  }

  submit(envelope: Record<string, unknown>): SubmitResponse {
    if (this.handle === 0n) throw new Error("host is closed");
    resetHolders();
    const rc = this.lib.symbols.thinking_host_submit(
      this.handle,
      JSON.stringify(envelope),
      outHolder,
      errHolder,
    );
    if (rc !== 0) {
      throw new Error(takeHolder(this.lib, errHolder) || "thinking_host_submit failed");
    }
    const text = takeHolder(this.lib, outHolder);
    if (errHolder[0] !== 0n) takeHolder(this.lib, errHolder);
    return JSON.parse(text) as SubmitResponse;
  }

  poll(maxEvents = 64, timeoutMs = 0): HostEvent[] {
    if (this.handle === 0n) return [];
    resetHolders();
    const rc = this.lib.symbols.thinking_host_poll(
      this.handle,
      maxEvents,
      timeoutMs,
      outHolder,
      errHolder,
    );
    if (rc !== 0) {
      throw new Error(takeHolder(this.lib, errHolder) || "thinking_host_poll failed");
    }
    const text = takeHolder(this.lib, outHolder);
    if (errHolder[0] !== 0n) takeHolder(this.lib, errHolder);
    return JSON.parse(text) as HostEvent[];
  }

  query(query: Record<string, unknown>): Record<string, unknown> {
    if (this.handle === 0n) throw new Error("host is closed");
    resetHolders();
    const rc = this.lib.symbols.thinking_host_query(
      this.handle,
      JSON.stringify(query),
      outHolder,
      errHolder,
    );
    if (rc !== 0) {
      throw new Error(takeHolder(this.lib, errHolder) || "thinking_host_query failed");
    }
    const text = takeHolder(this.lib, outHolder);
    if (errHolder[0] !== 0n) takeHolder(this.lib, errHolder);
    return JSON.parse(text) as Record<string, unknown>;
  }

  close(): void {
    if (this.handle === 0n) return;
    const handle = this.handle;
    this.handle = 0n;
    try {
      this.lib.symbols.thinking_host_free(handle);
    } catch {
      // host_free 失败无可恢复动作；保持 close 幂等。
    }
  }
}
