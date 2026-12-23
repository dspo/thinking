// engine:runtime Bun 测试垫片（语义对应 C++ 运行时：AbortSignal/定时器/事件外发）。
export interface AbortSignal {
  readonly aborted: boolean;
  throwIfAborted(): void;
  addEventListener(type: "abort", fn: () => void): void;
}

export interface AbortController {
  readonly signal: AbortSignal;
  abort(): void;
}

export function abortError(): Error {
  const err = new Error("aborted") as Error & { code?: string };
  err.name = "AbortError";
  err.code = "aborted";
  return err;
}

export function createAbortController(): AbortController {
  const listeners: Array<() => void> = [];
  let aborted = false;
  const signal: AbortSignal = {
    get aborted() {
      return aborted;
    },
    throwIfAborted() {
      if (aborted) throw abortError();
    },
    addEventListener(type, fn) {
      if (type !== "abort") return;
      if (aborted) return;
      listeners.push(fn);
    },
  };
  return {
    signal,
    abort() {
      if (aborted) return;
      aborted = true;
      for (const fn of [...listeners]) fn();
      listeners.length = 0;
    },
  };
}

export function sleep(ms: number): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

let nextTimer = 1;
const timers = new Map<number, ReturnType<typeof setTimeout>>();

export function setTimeoutShim(fn: () => void, ms: number): number {
  const id = nextTimer++;
  timers.set(
    id,
    setTimeout(() => {
      timers.delete(id);
      fn();
    }, ms),
  );
  return id;
}

export function clearTimeoutShim(handle: number): boolean {
  const t = timers.get(handle);
  if (t === undefined) return false;
  clearTimeout(t);
  timers.delete(handle);
  return true;
}

// 导出名与 engine:runtime 契约一致（垫片在模块内用 globalThis.setTimeout 规避重名）。
export { setTimeoutShim as setTimeout, clearTimeoutShim as clearTimeout };

export function now(): number {
  return Date.now();
}

export function traceId(): string {
  return "test-trace";
}

export function log(_level: string, msg: string): void {
  void msg;
}

export interface EngineEvent {
  type: string;
  payload: unknown;
}

const events: EngineEvent[] = [];
(globalThis as { __engineEvents?: EngineEvent[] }).__engineEvents = events;

export function emit(type: string, payload?: unknown): void {
  events.push({ type, payload });
}

export function drainEvents(type?: string): EngineEvent[] {
  const out = type === undefined ? [...events] : events.filter((e) => e.type === type);
  if (type === undefined) events.length = 0;
  else {
    for (let i = events.length - 1; i >= 0; i--) {
      if (events[i].type === type) events.splice(i, 1);
    }
  }
  return out;
}

export async function waitForEvent(
  predicate: (e: EngineEvent) => boolean,
  timeoutMs = 2000,
): Promise<EngineEvent> {
  const start = Date.now();
  for (;;) {
    const hit = events.find(predicate);
    if (hit !== undefined) return hit;
    if (Date.now() - start >= timeoutMs) throw new Error("waitForEvent timeout");
    await sleep(5);
  }
}

export function print(line?: string | unknown): void {
  void line;
}

export function exit(_code?: number): void {}
