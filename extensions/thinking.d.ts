// 扩展作者类型面（冻结接口见 docs/spec/extensions.md §1）。
// 既可作为全局声明在扩展源码中使用 defineExtension，也可显式 import type。

export type JsonValue =
  | null
  | boolean
  | number
  | string
  | JsonValue[]
  | { [key: string]: JsonValue };

export type JsonSchema = Record<string, unknown>;

export interface ContentBlock {
  type: string;
  [key: string]: unknown;
}

export interface ToolResult {
  output: string | ContentBlock[];
  isError?: boolean;
  details?: unknown;
}

export type Outcome =
  | { kind: "done"; result?: unknown }
  | { kind: "failed"; error: string; errorKind?: string }
  | { kind: "waiting"; waitingOn: string[]; checkpoint?: unknown }
  | { kind: "sleeping"; until: number; checkpoint?: unknown }
  | { kind: "yield"; phase: string; checkpoint?: unknown };

export interface AbortSignal {
  readonly aborted: boolean;
  throwIfAborted(): void;
  addEventListener(type: "abort", fn: () => void): void;
}

export type EffectResult =
  | { ok: true; value: unknown; hit?: boolean; executed?: boolean }
  | { ok: false; error: string; uncertain?: true; skipped?: true };

export interface StepCtx {
  readonly taskId: string;
  readonly sessionId: string;
  readonly phase: string;
  readonly checkpoint: unknown;
  readonly signal: AbortSignal;
  now(): number;
  random(): number;
  sleep(ms: number): Promise<void>;
  effect(
    kind: string,
    args: unknown,
    opts?: { class?: "pure" | "idempotent" | "atMostOnce"; onUncertain?: "ask" | "retry" | "skip" },
  ): Promise<EffectResult>;
  appendEntry(kind: string, body: unknown, parent?: string | null): void;
  setDoc(name: string, version: number, value: unknown): void;
  emitSignal(key: string, name: string, version: number, value: unknown): void;
  emit(type: string, payload?: unknown): void;
  log(level: string, msg: string): void;
}

export interface TaskDef {
  name: string;
  version: string;
  phases: Record<string, (ctx: StepCtx, checkpoint: unknown) => Promise<Outcome> | Outcome>;
}

export interface ToolDef {
  name: string;
  description: string;
  parameters: JsonSchema;
  outputSchema?: JsonSchema;
  replay: { class: "pure" | "idempotent" | "atMostOnce"; onUncertain?: "ask" | "retry" | "skip" };
  requires: ("fs.read" | "fs.write" | "process.exec" | "net" | "mcp" | "granted")[];
  readOnly?: boolean;
  requiresApproval?: boolean;
  mutatesThroughPaths?: (args: unknown) => string[];
  execute(args: unknown, ctx: StepCtx): Promise<ToolResult> | ToolResult;
}

export interface SectionDef {
  name: string;
  order?: number;
  render(ctx: { session: SessionSnapshot }): string | undefined;
}

export interface SessionSnapshot {
  sessionId?: string;
  cwd?: string;
  meta?: Record<string, unknown>;
  docs?: Record<string, unknown>;
  [key: string]: unknown;
}

export interface WrapDef {
  target: "generation" | "tool";
  hook:
    | "beforeRequest"
    | "afterResponse"
    | "onYield"
    | "afterTools"
    | "afterRun"
    | "beforeTool"
    | "afterTool";
  run(ctx: StepCtx, payload: unknown, next: () => unknown): Promise<unknown> | unknown;
}

export interface SignalDef {
  name: string;
  version: number;
  schema?: JsonSchema;
}

export interface CommandDef {
  name: string;
  run(
    ctx: StepCtx,
    args: unknown,
  ): Promise<{ result?: unknown } | void> | { result?: unknown } | void;
}

export interface ExtensionDefinition {
  name: string;
  version: string;
  tasks?: TaskDef[];
  tools?: ToolDef[];
  sections?: SectionDef[];
  wraps?: WrapDef[];
  signals?: SignalDef[];
  commands?: CommandDef[];
  descriptions?: Record<string, unknown>;
}

export function defineExtension(def: ExtensionDefinition): ExtensionDefinition;

declare global {
  function defineExtension(def: ExtensionDefinition): ExtensionDefinition;
}
