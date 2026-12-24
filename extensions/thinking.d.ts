// 扩展作者类型面（冻结接口见 docs/spec/extensions.md §1）。
// 既可作为全局声明在扩展源码中使用 defineExtension，也可显式 import type。

type JsonValue =
  | null
  | boolean
  | number
  | string
  | JsonValue[]
  | { [key: string]: JsonValue };

type JsonSchema = Record<string, unknown>;

interface ContentBlock {
  type: string;
  [key: string]: unknown;
}

interface ToolResult {
  output: string | ContentBlock[];
  isError?: boolean;
  details?: unknown;
  structuredContent?: unknown;
  [key: string]: unknown;
}

type Outcome =
  | { kind: "done"; result?: unknown }
  | { kind: "failed"; error: string; errorKind?: string }
  | { kind: "waiting"; waitingOn: string[]; checkpoint?: unknown }
  | { kind: "sleeping"; until: number; checkpoint?: unknown }
  | { kind: "yield"; phase?: string; nextPhase?: string; checkpoint?: unknown };

interface AbortSignal {
  readonly aborted: boolean;
  throwIfAborted(): void;
  addEventListener(type: "abort", fn: () => void): void;
}

type EffectResult =
  | { ok: true; value: unknown; hit?: boolean; executed?: boolean }
  | { ok: false; error: string; uncertain?: true; skipped?: true };

interface StepCtx {
  readonly taskId: string;
  readonly sessionId: string;
  readonly phase: string;
  readonly checkpoint: unknown;
  readonly signal: AbortSignal;
  readonly session: SessionSnapshot & {
    seq: number;
    entries: Record<string, unknown>;
    entryOrder: string[];
    docs: Record<string, { v: number; value: Record<string, unknown> }>;
    tasks: Record<string, Record<string, unknown>>;
    effects?: Record<string, Record<string, unknown>>;
    recipes: Record<string, Record<string, unknown>>;
    registry: { name: string; version: string; hash: string }[];
    host?: { platform: string; shell: string; home: string };
  };
  hash64(data: string): string;
  sha256(data: string): string;
  tag32(data: string): string;
  draftOp(op: Record<string, unknown>): void;
  callTool(name: string, args: unknown): Promise<ToolResult>;
  readTextFile(path: string): string | null;
  listDir(path: string): { name: string; isDir: boolean; size: number }[];
  renderRegistrySections(): Promise<{ name: string; origin: string; order: number; text: string }[]>;
  registryTools(): {
    name: string;
    origin: string;
    description: string;
    parameters: JsonSchema;
    requires: string[];
    readOnly: boolean;
    requiresApproval: boolean;
    replayClass: string;
  }[];
  toolInfo(name: string): {
    name: string;
    description: string;
    readOnly: boolean;
    requiresApproval: boolean;
    requires: string[];
  } | null;
  toolPaths(name: string, args: unknown): string[];
  runWraps(
    target: "generation" | "tool",
    hook: string,
    payload: unknown,
    finalFn: () => Promise<unknown> | unknown,
  ): Promise<unknown>;
  now(): number;
  currentSeq(): number;
  random(): number;
  sleep(ms: number): Promise<void>;
  /** 指定 phase（省略=当前 phase）下一个未使用的 effect ordinal；用于 yield checkpoint.effectBase 精确步进。 */
  nextEffectOrdinal(phase?: string): number;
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

interface TaskDef {
  name: string;
  version: string;
  phases: Record<string, (ctx: StepCtx, checkpoint: unknown) => Promise<Outcome> | Outcome>;
}

interface ToolDef {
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

interface SectionDef {
  name: string;
  order?: number;
  render(ctx: { session: SessionSnapshot; ctx?: StepCtx }): string | undefined | Promise<string | undefined>;
}

interface SessionSnapshot {
  sessionId?: string;
  cwd?: string;
  meta?: Record<string, unknown>;
  docs?: Record<string, unknown>;
  [key: string]: unknown;
}

interface WrapDef {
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

interface SignalDef {
  name: string;
  version: number;
  schema?: JsonSchema;
}

interface CommandDef {
  name: string;
  run(
    ctx: StepCtx,
    args: unknown,
  ): Promise<{ result?: unknown } | void> | { result?: unknown } | void;
}

interface DocDef {
  name: string;
  encoding?: "full" | "delta";
}

interface ExtensionDefinition {
  name: string;
  version: string;
  tasks?: TaskDef[];
  tools?: ToolDef[];
  sections?: SectionDef[];
  wraps?: WrapDef[];
  signals?: SignalDef[];
  commands?: CommandDef[];
  documents?: DocDef[];
  descriptions?: Record<string, unknown>;
}

function defineExtension(def: ExtensionDefinition): ExtensionDefinition;

function defineExtension(def: ExtensionDefinition): ExtensionDefinition;
