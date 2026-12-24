// 系统提示词静态原文与装配纯函数（冻结文本见 extensions.md §3）。
export const PREAMBLE_TEXT =
  "You are a thinking assistant working inside Thinking, a durable coding agent. Work with the user toward their goals in this workspace, using your own judgment along the way.";

export const HARNESS_SECTION_TEXT =
  "# Harness\n\n- Your text output is rendered as GitHub-flavored markdown.\n- Prefer the dedicated tools (Ls, Grep, Glob, Read) over shell commands for listing, searching, and reading files.\n- Prefer few, information-dense steps. Before acting, consider what you will need next: fetch files you already know you'll read, and run checks you already know you'll need, in the same batch. Group independent reads together and apply writes after them, rather than interleaving read→write→read→write.\n- Reference code as `file_path:line_number`.\n- <harness type=\"…\">…</harness> blocks in messages are injected by the harness, not the user. Budget notices mean you should start wrapping up; doom notices mean your last calls repeated—take a different next step.\n- A denied tool call means the user rejected that action—adjust your approach instead of retrying it unchanged.";

export const DISCIPLINE_SECTION_TEXT =
  "# Discipline\n\n- When you have enough information to act, act. Do not re-derive facts already established in the conversation, re-litigate a decision the user has already made, or narrate options you will not pursue. If you are weighing a choice, give a recommendation, not an exhaustive survey.\n- Ground claims in what you read or ran in this session, and cite code as `file_path:line`. A check counts as passed only if you executed it here.\n- Report outcomes faithfully: if tests fail, say so with the output; if a step was skipped, say that; when something is done and verified, state it plainly.";

export const FINISHING_SECTION_TEXT =
  "# Finishing\n\n- When the evidence is sufficient to support a conclusion, deliver it. Do not keep expanding verification for marginal gains; mark residual uncertainty as open questions instead.\n- Do not stop while work the user asked for is still owed. If blocked, say what blocks you and deliver what you have, with the remaining gaps listed explicitly.";

export const CONTEXT_MANAGEMENT_SECTION_TEXT =
  "# Context management\n\n- When the conversation grows long, some or all of the current context is summarized; the summary, with remaining unsummarized context, carries the work forward — you don't need to wrap up early because the context is long.\n- Budget notices via <harness type=\"budget\"> tell you how much context remains; treat them as a signal to converge.";

export const PROJECT_INSTRUCTIONS_PREAMBLE_LINE =
  "Codebase and user instructions are shown below. Adhere to them closely; where they conflict with default behavior, they take precedence.";

export const TOOL_CURATED_SUMMARIES: Record<string, string> = {
  Read: "Read a file (numbered lines, head-contiguous truncation with a resume offset).",
  Write: "Write content to a file, overwriting it (parent dirs auto-created).",
  Edit: "Edit a file via a line-anchored hashline patch (atomic all-or-nothing write).",
  Ls: "List directory entries (sorted; long=true adds kind/size/mtime columns).",
  Grep: "Search file contents with a JS RegExp, returning file:line:content rows.",
  Glob: "Find files/dirs by glob pattern (supports **, *, ?).",
  Bash: "Run a shell command via /bin/sh -c and capture stdout/stderr/exit code (per-call timeout).",
  "read-image": "Read an image file into the conversation as an image content block.",
  spill_read: "Retrieve the full text of a tool output that was spilled out of context.",
  codemode: "Write and run a JS script that orchestrates the session's other tools.",
  todo_read: "Read the conversation's shared TODO plan as a hashline-numbered JSON document.",
  todo_write: "Create or restructure the shared TODO plan groups and completion records.",
};

export interface ToolSummaryInput {
  name: string;
  description?: string;
}

export function firstSentence(description: string): string {
  const text = description.trim();
  if (text === "") return "";
  const dot = text.indexOf(".");
  return (dot >= 0 ? text.slice(0, dot) : text).trim();
}

export function toolSummary(tool: ToolSummaryInput): string {
  const curated = TOOL_CURATED_SUMMARIES[tool.name];
  if (curated !== undefined) return curated;
  return firstSentence(tool.description ?? "");
}

export function buildToolsSection(tools: ToolSummaryInput[]): string | undefined {
  const lines: string[] = [];
  for (const tool of tools) {
    if (!tool || typeof tool.name !== "string" || tool.name === "") continue;
    const summary = toolSummary(tool);
    lines.push(`- ${tool.name}: ${summary}`);
  }
  if (lines.length === 0) return undefined;
  return `# Tools\n\n${lines.join("\n")}\n\nAdditional tools may be available.`;
}

export interface EnvironmentMeta {
  cwd?: unknown;
  projectRoot?: unknown;
  projectDirs?: unknown;
}

export interface EnvironmentHost {
  platform?: unknown;
  shell?: unknown;
}

export function buildEnvironmentSection(meta: EnvironmentMeta, host: EnvironmentHost): string | undefined {
  const lines: string[] = [];
  if (typeof meta.cwd === "string" && meta.cwd !== "") lines.push(`- cwd: ${meta.cwd}`);
  if (typeof meta.projectRoot === "string" && meta.projectRoot !== "") {
    lines.push(`- project root: ${meta.projectRoot}`);
  }
  if (Array.isArray(meta.projectDirs)) {
    const dirs = meta.projectDirs.filter((item): item is string => typeof item === "string" && item !== "");
    if (dirs.length > 0) {
      lines.push("- project directories:");
      for (const dir of dirs) lines.push(`  - ${dir}`);
    }
  }
  if (typeof host.platform === "string" && host.platform !== "") lines.push(`- platform: ${host.platform}`);
  if (typeof host.shell === "string" && host.shell !== "") lines.push(`- shell: ${host.shell}`);
  if (lines.length === 0) return undefined;
  return `# Environment\n\n${lines.join("\n")}`;
}

export function buildAddendumSection(agent: Record<string, unknown>): string | undefined {
  const append = agent.systemPromptAppend;
  if (typeof append !== "string") return undefined;
  const trimmed = append.trim();
  return trimmed === "" ? undefined : trimmed;
}
