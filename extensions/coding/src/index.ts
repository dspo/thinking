import { dispatchCodingTool, patchPaths } from "./tools.ts";

function argsRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

function pathArgs(value: unknown): string[] {
  const path = argsRecord(value).path;
  return typeof path === "string" ? [path] : [];
}

function editPaths(value: unknown): string[] {
  const input = argsRecord(value).input;
  return typeof input === "string" ? patchPaths(input) : [];
}

export default defineExtension({
  name: "coding",
  version: "0.1.0",
  descriptions: {
    summary: "Read/Write/Edit/Ls/Grep/Glob/Bash/read-image/todo_read/todo_write coding tools.",
  },
  tools: [
    {
      name: "Read",
      description: "Read a file (numbered lines, head-contiguous truncation with a resume offset).",
      parameters: {
        type: "object",
        properties: {
          path: { type: "string" },
          offset: { type: "integer" },
          limit: { type: "integer" },
        },
        required: ["path"],
      },
      replay: { class: "pure" },
      requires: ["fs.read"],
      readOnly: true,
      execute: async (args, ctx) => await dispatchCodingTool("Read", argsRecord(args), ctx),
    },
    {
      name: "Write",
      description: "Write content to a file, overwriting it (parent dirs auto-created).",
      parameters: {
        type: "object",
        properties: { path: { type: "string" }, content: { type: "string" } },
        required: ["path", "content"],
      },
      replay: { class: "idempotent" },
      requires: ["fs.write"],
      requiresApproval: true,
      mutatesThroughPaths: pathArgs,
      execute: async (args, ctx) => await dispatchCodingTool("Write", argsRecord(args), ctx),
    },
    {
      name: "Edit",
      description: "Edit a file via a line-anchored hashline patch (atomic all-or-nothing write).",
      parameters: {
        type: "object",
        properties: { input: { type: "string" } },
        required: ["input"],
      },
      replay: { class: "atMostOnce" },
      requires: ["fs.write"],
      requiresApproval: true,
      mutatesThroughPaths: editPaths,
      execute: async (args, ctx) => await dispatchCodingTool("Edit", argsRecord(args), ctx),
    },
    {
      name: "Ls",
      description: "List directory entries (sorted; long=true adds kind/size/mtime columns).",
      parameters: {
        type: "object",
        properties: { path: { type: "string" }, long: { type: "boolean" } },
      },
      replay: { class: "pure" },
      requires: ["fs.read"],
      readOnly: true,
      execute: async (args, ctx) => await dispatchCodingTool("Ls", argsRecord(args), ctx),
    },
    {
      name: "Grep",
      description: "Search file contents with a JS RegExp, returning file:line:content rows.",
      parameters: {
        type: "object",
        properties: {
          pattern: { type: "string" },
          path: { type: "string" },
          glob: { type: "string" },
          ignoreCase: { type: "boolean" },
          limit: { type: "integer" },
        },
        required: ["pattern"],
      },
      replay: { class: "pure" },
      requires: ["fs.read"],
      readOnly: true,
      execute: async (args, ctx) => await dispatchCodingTool("Grep", argsRecord(args), ctx),
    },
    {
      name: "Glob",
      description: "Find files/dirs by glob pattern (supports **, *, ?).",
      parameters: {
        type: "object",
        properties: { pattern: { type: "string" }, path: { type: "string" } },
        required: ["pattern"],
      },
      replay: { class: "pure" },
      requires: ["fs.read"],
      readOnly: true,
      execute: async (args, ctx) => await dispatchCodingTool("Glob", argsRecord(args), ctx),
    },
    {
      name: "Bash",
      description: "Run a shell command via /bin/sh -c and capture stdout/stderr/exit code (per-call timeout).",
      parameters: {
        type: "object",
        properties: { command: { type: "string" }, timeoutMs: { type: "integer" } },
        required: ["command"],
      },
      replay: { class: "atMostOnce" },
      requires: ["process.exec"],
      requiresApproval: true,
      execute: async (args, ctx) => await dispatchCodingTool("Bash", argsRecord(args), ctx),
    },
    {
      name: "read-image",
      description: "Read an image file into the conversation as an image content block.",
      parameters: {
        type: "object",
        properties: { path: { type: "string" } },
        required: ["path"],
      },
      replay: { class: "pure" },
      requires: ["fs.read"],
      readOnly: true,
      execute: async (args, ctx) => await dispatchCodingTool("read-image", argsRecord(args), ctx),
    },
    {
      name: "todo_read",
      description:
        "Read the conversation's shared TODO plan. Returns a hashline-tagged JSON document ([todo#TAG] then N:TEXT lines) of {v:1,todos,groups}; users can edit or erase it at any time, so re-read before picking the next step.",
      parameters: {
        type: "object",
        properties: {},
      },
      replay: { class: "pure" },
      requires: [],
      readOnly: true,
      execute: async (args, ctx) => await dispatchCodingTool("todo_read", argsRecord(args), ctx),
    },
    {
      name: "todo_write",
      description:
        "Create or restructure the shared TODO plan groups with {groups:[{id?, title, todos?:[{id?, title, status?, origin?, note?, summary?, verification?, commitSubject?}]}]}. Known group ids rename/keep that group; known item ids keep identity, title and state unless fields are supplied (an input title on a known item is validated but not applied); unknown or omitted item ids are generated (t-1, t-2, ...) and start pending; grouped items you omit are removed; group titles must be unique; loose drafts (todos lane) are never touched. Only one item may be in_progress (the last one marked stays, earlier ones are demoted to pending). When marking a step done, record summary, verification (a check you actually ran), and commitSubject; reopening a done item drops its old completion record unless restated. Invalid input is rejected without modifying the plan.",
      parameters: {
        type: "object",
        properties: {
          groups: {
            type: "array",
            items: {
              type: "object",
              properties: {
                id: { type: "string" },
                title: { type: "string" },
                todos: {
                  type: "array",
                  items: {
                    type: "object",
                    properties: {
                      id: { type: "string" },
                      title: { type: "string" },
                      status: { type: "string", enum: ["pending", "in_progress", "done"] },
                      origin: { type: "string", enum: ["agent", "user"] },
                      note: { type: "string" },
                      summary: { type: "string" },
                      verification: { type: "string" },
                      commitSubject: { type: "string" },
                    },
                    required: ["title"],
                  },
                },
              },
              required: ["title"],
            },
          },
        },
        required: ["groups"],
      },
      replay: { class: "idempotent" },
      requires: [],
      execute: async (args, ctx) => await dispatchCodingTool("todo_write", argsRecord(args), ctx),
    },
  ],
});
