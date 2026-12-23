// 运行时 JS API 声明（由 C++ 运行时 / Bun 测试垫片提供实现）。
declare module "engine:runtime" {
  export interface AbortSignal {
    readonly aborted: boolean;
    throwIfAborted(): void;
    addEventListener(type: "abort", fn: () => void): void;
  }
  export interface AbortController {
    readonly signal: AbortSignal;
    abort(): void;
  }
  export function createAbortController(): AbortController;
  export function sleep(ms: number): Promise<void>;
  export function setTimeout(fn: () => void, ms: number): number;
  export function clearTimeout(handle: number): boolean;
  export function now(): number;
  export function traceId(): string;
  export function log(level: string, msg: string): void;
  export function emit(type: string, payload?: unknown): void;
  export function print(line?: string | unknown): void;
  export function exit(code?: number): void;
}

declare module "engine:net" {
  export interface NetRequest {
    url: string;
    method?: string;
    headers?: string[];
    body?: string;
    signal?: import("engine:runtime").AbortSignal;
  }
  export interface NetResponse {
    status: number;
    headers: Record<string, string>;
    body: string;
  }
  export function fetch(req: NetRequest): Promise<NetResponse>;
}

declare module "engine:crypto" {
  export function randomBytes(n: number): Uint8Array;
  export function sha256(data: string | Uint8Array | ArrayBuffer): string;
}

declare module "engine:granted" {
  export function read(path: string): string;
  export function write(path: string, content: string): void;
  export function readStore(name: string, key: string): string;
  export function writeStore(name: string, key: string, value: string): void;
}
