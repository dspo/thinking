// TUI Slash 命令解析、校验与补全（纯函数，便于单测且不依赖 Ink）。
export interface SlashCommandSpec {
  name: string;
  usage: string;
  summary: string;
}

export const SLASH_COMMANDS: readonly SlashCommandSpec[] = [
  { name: "model", usage: "/model [name]", summary: "选择模型（列表面板）或按名称设置" },
  { name: "effort", usage: "/effort off|low|medium|high|max", summary: "设置推理强度" },
  { name: "compact", usage: "/compact [instructions]", summary: "压缩上下文" },
  { name: "access", usage: "/access full|sandbox", summary: "设置访问围栏" },
  { name: "approval", usage: "/approval auto|ask", summary: "设置审批模式" },
  { name: "fork", usage: "/fork [entryId]", summary: "从某条 entry fork 会话" },
  { name: "rename", usage: "/rename <title>", summary: "重命名会话" },
  { name: "export", usage: "/export [md|jsonl]", summary: "导出会话" },
  { name: "login", usage: "/login", summary: "打开 OpenCode 登录卡" },
  { name: "new", usage: "/new", summary: "新建会话" },
  { name: "sessions", usage: "/sessions", summary: "会话列表" },
  { name: "inspect", usage: "/inspect", summary: "检查面板" },
  { name: "help", usage: "/help", summary: "帮助" },
  { name: "quit", usage: "/quit", summary: "退出" },
];

export const EFFORT_VALUES = ["off", "low", "medium", "high", "max"] as const;
export const ACCESS_VALUES = ["full", "sandbox"] as const;
export const APPROVAL_VALUES = ["auto", "ask"] as const;
export const EXPORT_FORMATS = ["md", "jsonl"] as const;

export interface ParsedSlashCommand {
  /** 命令名（不含前导 /，小写）。 */
  name: string;
  /** 空格后的原始参数文本（trim 后）。 */
  arg: string;
  /** 原始输入。 */
  raw: string;
  known: boolean;
}

export interface ValidatedSlashCommand extends ParsedSlashCommand {
  valid: boolean;
  error?: string;
  usage?: string;
}

export interface SlashCommandHelp {
  name: string;
  usage: string;
  summary: string;
}

export function commandHelpList(): SlashCommandHelp[] {
  return SLASH_COMMANDS.map((spec) => ({ ...spec }));
}

export function findSlashCommand(name: string): SlashCommandSpec | null {
  const needle = name.trim().toLowerCase();
  for (const spec of SLASH_COMMANDS) {
    if (spec.name === needle) return spec;
  }
  return null;
}

/** 解析以 `/` 开头的输入；非 slash 输入返回 null。 */
export function parseSlashCommand(input: string): ParsedSlashCommand | null {
  const trimmed = input.trim();
  if (!trimmed.startsWith("/")) return null;
  const body = trimmed.slice(1);
  const space = body.search(/\s/);
  const name = (space === -1 ? body : body.slice(0, space)).toLowerCase();
  const arg = space === -1 ? "" : body.slice(space + 1).trim();
  return {
    name,
    arg,
    raw: input,
    known: findSlashCommand(name) !== null,
  };
}

/**
 * 补全候选：仅当输入以 `/` 开头且尚未输入空格时返回匹配的完整命令（含 `/`）。
 * 空前缀 `/` 返回全部命令。
 */
export function completeCommand(input: string): string[] {
  const raw = input;
  if (!raw.startsWith("/")) return [];
  if (/\s/.test(raw)) return [];
  const prefix = raw.slice(1).toLowerCase();
  return SLASH_COMMANDS.filter((spec) => spec.name.startsWith(prefix)).map(
    (spec) => `/${spec.name}`,
  );
}

/** 把补全候选应用到输入：返回补全后的文本（无候选时返回原文本）。 */
export function applyCompletion(input: string, index = 0): string {
  const candidates = completeCommand(input);
  if (candidates.length === 0) return input;
  const chosen = candidates[Math.max(0, Math.min(index, candidates.length - 1))];
  return chosen !== undefined ? `${chosen} ` : input;
}

function validateKnown(command: ParsedSlashCommand): string | undefined {
  const { name, arg } = command;
  switch (name) {
    case "model":
      return undefined;
    case "effort":
      return (EFFORT_VALUES as readonly string[]).includes(arg)
        ? undefined
        : "用法：/effort off|low|medium|high|max";
    case "compact":
      return undefined;
    case "access":
      return (ACCESS_VALUES as readonly string[]).includes(arg)
        ? undefined
        : "用法：/access full|sandbox";
    case "approval":
      return (APPROVAL_VALUES as readonly string[]).includes(arg)
        ? undefined
        : "用法：/approval auto|ask";
    case "fork":
      return undefined;
    case "rename":
      return arg === "" ? "用法：/rename <title>" : undefined;
    case "export":
      return arg === "" || (EXPORT_FORMATS as readonly string[]).includes(arg)
        ? undefined
        : "用法：/export [md|jsonl]";
    case "login":
    case "new":
    case "sessions":
    case "inspect":
    case "help":
    case "quit":
      return arg === "" ? undefined : "该命令不接受参数";
    default:
      return `unknown command: /${name}`;
  }
}

export function validateSlashCommand(
  input: string | ParsedSlashCommand,
): ValidatedSlashCommand | null {
  const parsed = typeof input === "string" ? parseSlashCommand(input) : input;
  if (parsed === null) return null;
  const spec = findSlashCommand(parsed.name);
  if (spec === null) {
    return { ...parsed, known: false, valid: false, error: `unknown command: /${parsed.name}` };
  }
  const error = validateKnown(parsed);
  if (error !== undefined) {
    return { ...parsed, known: true, valid: false, error, usage: spec.usage };
  }
  return { ...parsed, known: true, valid: true, usage: spec.usage };
}

/** 导出文件名：thinking-export-<session 前缀>-<timestamp>.<md|jsonl>。 */
export function exportFileName(
  sessionId: string,
  format: "markdown" | "jsonl" | "md" = "markdown",
  nowMs: number = Date.now(),
): string {
  const safeSession = sessionId.replace(/[^a-zA-Z0-9_-]/g, "").slice(0, 12) || "session";
  const ext = format === "jsonl" ? "jsonl" : "md";
  const stamp = new Date(nowMs).toISOString().replace(/[:.]/g, "-");
  return `thinking-export-${safeSession}-${stamp}.${ext}`;
}
