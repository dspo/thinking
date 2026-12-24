// 会话 TODO 计划（`todo` 文档）：TodoFile schema、容错读取、todo_write 校验/合并。
//
// 数据模型对齐 pi-harness todos：
//   TodoFile { v:1, todos: Todo[]（散件草稿道）, groups: TodoGroup[] }
//   TodoGroup { id:'g-<base36>', title, todos: Todo[] }
//   Todo { id:'t-<base36>', title（单行压缩）, status, origin, note?, summary?, verification?, commitSubject? }
// 旧会话遗留 `{items:[{id,text,status}]}` 或坏形状在读取时 coerce 成空计划（{v:1,todos:[],groups:[]}）。
import { docValue } from "./textfile_state.ts";

export type TodoStatus = "pending" | "in_progress" | "done";
export type TodoOrigin = "agent" | "user";

export interface Todo {
  id: string;
  title: string;
  status: TodoStatus;
  origin: TodoOrigin;
  note?: string;
  summary?: string;
  verification?: string;
  commitSubject?: string;
}

export interface TodoGroup {
  id: string;
  title: string;
  todos: Todo[];
}

export interface TodoFile {
  v: 1;
  todos: Todo[];
  groups: TodoGroup[];
}

export function emptyPlan(): TodoFile {
  return { v: 1, todos: [], groups: [] };
}

const STATUSES: readonly TodoStatus[] = ["pending", "in_progress", "done"];
const ID_PATTERN = /^t-[A-Za-z0-9]+$/;
const GROUP_ID_PATTERN = /^g-[A-Za-z0-9]+$/;

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

/** 单行标题：空白压缩为一个空格并去首尾。 */
export function compressTitle(value: unknown): string {
  return typeof value === "string" ? value.replace(/\s+/g, " ").trim() : "";
}

function isStatus(value: unknown): value is TodoStatus {
  return typeof value === "string" && (STATUSES as readonly string[]).includes(value);
}

function copyTodo(todo: Todo): Todo {
  const out: Todo = {
    id: todo.id,
    title: todo.title,
    status: todo.status,
    origin: todo.origin,
  };
  if (todo.note !== undefined) out.note = todo.note;
  if (todo.summary !== undefined) out.summary = todo.summary;
  if (todo.verification !== undefined) out.verification = todo.verification;
  if (todo.commitSubject !== undefined) out.commitSubject = todo.commitSubject;
  return out;
}

function copyPlan(plan: TodoFile): TodoFile {
  return {
    v: 1,
    todos: plan.todos.map(copyTodo),
    groups: plan.groups.map((group) => ({
      id: group.id,
      title: group.title,
      todos: group.todos.map(copyTodo),
    })),
  };
}

function coerceTodo(raw: unknown): Todo | null {
  if (!isRecord(raw)) return null;
  const id = typeof raw.id === "string" ? raw.id : "";
  const title = compressTitle(raw.title);
  if (id === "" || title === "") return null;
  const status = isStatus(raw.status) ? raw.status : "pending";
  const origin: TodoOrigin = raw.origin === "user" ? "user" : "agent";
  const todo: Todo = { id, title, status, origin };
  for (const field of ["note", "summary", "verification", "commitSubject"] as const) {
    const value = raw[field];
    if (typeof value === "string" && value !== "") todo[field] = value;
  }
  return todo;
}

function coerceGroup(raw: unknown): TodoGroup | null {
  if (!isRecord(raw)) return null;
  const id = typeof raw.id === "string" ? raw.id : "";
  const title = compressTitle(raw.title);
  if (id === "" || title === "" || !Array.isArray(raw.todos)) return null;
  const todos: Todo[] = [];
  for (const entry of raw.todos) {
    const todo = coerceTodo(entry);
    if (todo !== null) todos.push(todo);
  }
  return { id, title, todos };
}

/** 旧形状/坏形状统一 coerce 成空计划；合法 v1 保留可识别条目。 */
export function coerceTodoPlan(raw: unknown): TodoFile {
  if (!isRecord(raw)) return emptyPlan();
  if (raw.v !== 1 || !Array.isArray(raw.todos) || !Array.isArray(raw.groups)) {
    return emptyPlan();
  }
  const todos: Todo[] = [];
  for (const entry of raw.todos) {
    const todo = coerceTodo(entry);
    if (todo !== null) todos.push(todo);
  }
  const groups: TodoGroup[] = [];
  for (const entry of raw.groups) {
    const group = coerceGroup(entry);
    if (group !== null) groups.push(group);
  }
  return { v: 1, todos, groups };
}

export function readTodoPlan(ctx: StepCtx): TodoFile {
  return coerceTodoPlan(docValue(ctx, "todo"));
}

/** 稳定可读的 JSON 文本：todo_read 的编号行内容与 todo_write 的 tag/字节数都以此为准。 */
export function planToText(plan: TodoFile): string {
  return JSON.stringify(plan, null, 2);
}

function maxIdSuffix(ids: Iterable<string>, prefix: string): number {
  let max = 0;
  for (const id of ids) {
    if (!id.startsWith(prefix + "-")) continue;
    const suffix = id.slice(prefix.length + 1);
    if (!/^[0-9]+$/.test(suffix)) continue;
    max = Math.max(max, Number.parseInt(suffix, 10));
  }
  return max;
}

function allIds(plan: TodoFile): Set<string> {
  const ids = new Set<string>();
  for (const todo of plan.todos) ids.add(todo.id);
  for (const group of plan.groups) {
    ids.add(group.id);
    for (const todo of group.todos) ids.add(todo.id);
  }
  return ids;
}

function nextId(plan: TodoFile, prefix: string, extraTaken: Set<string>): string {
  const taken = allIds(plan);
  for (const id of extraTaken) taken.add(id);
  let n = maxIdSuffix(taken, prefix) + 1;
  let id = `${prefix}-${n.toString(36)}`;
  while (taken.has(id)) {
    n += 1;
    id = `${prefix}-${n.toString(36)}`;
  }
  return id;
}

export type TodoWriteResult =
  | { ok: true; plan: TodoFile }
  | { ok: false; error: string };

function errorResult(error: string): TodoWriteResult {
  return { ok: false, error };
}

function validateStringField(
  raw: Record<string, unknown>,
  key: "note" | "summary" | "verification" | "commitSubject",
): { ok: true; present: boolean; value: string } | { ok: false; error: string } {
  if (!(key in raw) || raw[key] === undefined || raw[key] === null) {
    return { ok: true, present: false, value: "" };
  }
  if (typeof raw[key] !== "string") {
    return { ok: false, error: `${key} must be a string` };
  }
  return { ok: true, present: true, value: raw[key] as string };
}

function applyFields(
  base: Todo,
  raw: Record<string, unknown>,
  isNew: boolean,
): { ok: true; todo: Todo } | { ok: false; error: string } {
  const todo = copyTodo(base);
  const wasDone = base.status === "done";
  if ("status" in raw && raw.status !== undefined && raw.status !== null) {
    if (!isStatus(raw.status)) return { ok: false, error: "invalid status" };
    todo.status = raw.status;
  } else if (isNew) {
    todo.status = "pending";
  }
  if ("origin" in raw && raw.origin !== undefined && raw.origin !== null) {
    if (raw.origin !== "agent" && raw.origin !== "user") return { ok: false, error: "invalid origin" };
    todo.origin = raw.origin;
  } else if (isNew) {
    todo.origin = "agent";
  }
  if (wasDone && "status" in raw && raw.status !== undefined && raw.status !== "done") {
    delete todo.summary;
    delete todo.verification;
    delete todo.commitSubject;
  }
  for (const key of ["note", "summary", "verification", "commitSubject"] as const) {
    const field = validateStringField(raw, key);
    if (!field.ok) return field;
    if (!field.present) continue;
    if (field.value === "") delete todo[key];
    else todo[key] = field.value;
  }
  return { ok: true, todo };
}

/**
 * `todo_write`：按 pi-harness writeGroups 语义重建 groups（缺失组删除、缺失条目删除、
 * 已知条目 id 保留身份/标题并可用显式字段更新状态/完成记录、未知/缺省 id 生成新 pending
 * 步骤、散件草稿道原样保留、组标题唯一、组/条目 id 唯一）。非法输入整批拒绝不落盘。
 */
export function applyTodoWrite(currentRaw: unknown, args: unknown): TodoWriteResult {
  const current = coerceTodoPlan(currentRaw);
  if (!isRecord(args)) return errorResult("arguments must be an object");
  if (!Array.isArray(args.groups)) return errorResult("groups array required");
  const currentGroups = new Map<string, TodoGroup>();
  const existingItems = new Map<string, Todo>();
  const looseIds = new Set(current.todos.map((todo) => todo.id));
  const universe = new Set<string>();
  for (const todo of current.todos) {
    universe.add(todo.id);
    existingItems.set(todo.id, todo);
  }
  for (const group of current.groups) {
    universe.add(group.id);
    currentGroups.set(group.id, group);
    for (const todo of group.todos) {
      universe.add(todo.id);
      existingItems.set(todo.id, todo);
    }
  }

  const claimed = new Set<string>();
  const minted = new Set<string>();
  const mintedGroups = new Set<string>();
  const usedGroupIds = new Set<string>();
  const usedTitles = new Set<string>();
  const groups: TodoGroup[] = [];

  for (const rawGroup of args.groups) {
    if (!isRecord(rawGroup)) return errorResult("group must be an object");
    const title = compressTitle(rawGroup.title);
    if (title === "") return errorResult("group title must be non-empty");
    let groupId: string;
    if (rawGroup.id !== undefined && rawGroup.id !== null) {
      if (typeof rawGroup.id !== "string" || !GROUP_ID_PATTERN.test(rawGroup.id)) {
        return errorResult("invalid group id");
      }
      if (!currentGroups.has(rawGroup.id)) return errorResult("unknown group id");
      if (usedGroupIds.has(rawGroup.id)) return errorResult("duplicate group id");
      groupId = rawGroup.id;
    } else {
      groupId = nextId(current, "g", new Set([...usedGroupIds, ...mintedGroups]));
      while (
        universe.has(groupId) ||
        usedGroupIds.has(groupId) ||
        mintedGroups.has(groupId)
      ) {
        const suffix = Number.parseInt(groupId.slice(2), 36) + 1;
        groupId = `g-${suffix.toString(36)}`;
      }
      mintedGroups.add(groupId);
    }
    usedGroupIds.add(groupId);
    if (usedTitles.has(title)) return errorResult("duplicate group title");
    usedTitles.add(title);

    const rawTodos = rawGroup.todos;
    if (rawTodos !== undefined && rawTodos !== null && !Array.isArray(rawTodos)) {
      return errorResult("group todos must be an array");
    }
    const steps: Todo[] = [];
    for (const rawTodo of (rawTodos ?? []) as unknown[]) {
      if (!isRecord(rawTodo)) return errorResult("todo item must be an object");
      const stepTitle = compressTitle(rawTodo.title);
      if (stepTitle === "") return errorResult("todo title must be non-empty");
      const hasId = rawTodo.id !== undefined && rawTodo.id !== null;
      if (hasId) {
        if (typeof rawTodo.id !== "string" || rawTodo.id === "") {
          return errorResult("invalid todo id");
        }
        const id = rawTodo.id;
        if (looseIds.has(id)) return errorResult("loose draft cannot be moved into a group");
        if (claimed.has(id)) return errorResult("duplicate todo id");
        const existing = existingItems.get(id);
        if (existing !== undefined) {
          claimed.add(id);
          // 与 pi-harness writeGroups 对齐：已知条目的 title 保留原值（入参 title 仍需通过非空校验）。
          const updated = applyFields(existing, rawTodo, false);
          if (!updated.ok) return updated;
          steps.push(updated.todo);
        } else {
          if (!ID_PATTERN.test(id)) return errorResult("invalid todo id");
          if (universe.has(id) || minted.has(id)) return errorResult("duplicate todo id");
          minted.add(id);
          const base: Todo = { id, title: stepTitle, status: "pending", origin: "agent" };
          const updated = applyFields(base, rawTodo, true);
          if (!updated.ok) return updated;
          steps.push(updated.todo);
        }
      } else {
        let id = nextId(current, "t", new Set([...claimed, ...minted]));
        while (universe.has(id) || claimed.has(id) || minted.has(id)) {
          const suffix = Number.parseInt(id.slice(2), 36) + 1;
          id = `t-${suffix.toString(36)}`;
        }
        minted.add(id);
        const base: Todo = { id, title: stepTitle, status: "pending", origin: "agent" };
        const updated = applyFields(base, rawTodo, true);
        if (!updated.ok) return updated;
        steps.push(updated.todo);
      }
    }
    groups.push({ id: groupId, title, todos: steps });
  }

  // 组标题在结果文件中唯一：未列出（将被删）的旧组标题仍算占位，避免无 id 新组静默替换。
  const finalTitles = new Map<string, string>();
  for (const group of groups) finalTitles.set(group.id, group.title);
  for (const existing of current.groups) {
    if (!finalTitles.has(existing.id)) finalTitles.set(existing.id, existing.title);
  }
  const seenTitles = new Set<string>();
  for (const title of finalTitles.values()) {
    if (seenTitles.has(title)) return errorResult("duplicate group title");
    seenTitles.add(title);
  }

  // 单 in_progress 约束：多个显式/保留的 in_progress 时后者生效，前者降回 pending。
  let lastInProgress: { group: TodoGroup; todo: Todo } | null = null;
  for (const group of groups) {
    for (const todo of group.todos) {
      if (todo.status !== "in_progress") continue;
      if (lastInProgress !== null) {
        lastInProgress.todo.status = "pending";
      }
      lastInProgress = { group, todo };
    }
  }

  const plan: TodoFile = {
    v: 1,
    todos: current.todos.map(copyTodo),
    groups,
  };
  return { ok: true, plan };
}
