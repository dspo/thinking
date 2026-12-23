import { describe, expect, test } from "bun:test";
import {
  SLASH_COMMANDS,
  applyCompletion,
  commandHelpList,
  completeCommand,
  exportFileName,
  parseSlashCommand,
  validateSlashCommand,
} from "../../tui/src/commands.ts";

describe("tui slash commands", () => {
  test("parseSlashCommand 解析命令与参数，非 slash 返回 null", () => {
    expect(parseSlashCommand("hello")).toBeNull();
    expect(parseSlashCommand("/model gpt-5")).toEqual({
      name: "model",
      arg: "gpt-5",
      raw: "/model gpt-5",
      known: true,
    });
    const compact = parseSlashCommand("  /compact keep decisions  ");
    expect(compact?.name).toBe("compact");
    expect(compact?.arg).toBe("keep decisions");
    const unknown = parseSlashCommand("/nope x");
    expect(unknown?.known).toBe(false);
  });

  test("validateSlashCommand 校验全部命令与枚举参数", () => {
    const names = SLASH_COMMANDS.map((spec) => spec.name);
    expect(names).toEqual([
      "model",
      "effort",
      "compact",
      "access",
      "approval",
      "fork",
      "rename",
      "export",
      "login",
      "new",
      "sessions",
      "inspect",
      "help",
      "quit",
    ]);
    const validInput: Record<string, string> = {
      model: "/model",
      effort: "/effort high",
      compact: "/compact",
      access: "/access full",
      approval: "/approval auto",
      fork: "/fork",
      rename: "/rename title",
      export: "/export",
      login: "/login",
      new: "/new",
      sessions: "/sessions",
      inspect: "/inspect",
      help: "/help",
      quit: "/quit",
    };
    for (const name of names) {
      expect(validateSlashCommand(validInput[name] ?? `/${name}`)?.valid).toBe(true);
    }
    expect(validateSlashCommand("/effort")?.valid).toBe(false);
    expect(validateSlashCommand("/access")?.valid).toBe(false);
    expect(validateSlashCommand("/approval")?.valid).toBe(false);
    expect(validateSlashCommand("/effort high")?.valid).toBe(true);
    expect(validateSlashCommand("/effort ultra")?.valid).toBe(false);
    expect(validateSlashCommand("/access sandbox")?.valid).toBe(true);
    expect(validateSlashCommand("/access nope")?.valid).toBe(false);
    expect(validateSlashCommand("/approval ask")?.valid).toBe(true);
    expect(validateSlashCommand("/approval maybe")?.valid).toBe(false);
    expect(validateSlashCommand("/export jsonl")?.valid).toBe(true);
    expect(validateSlashCommand("/export pdf")?.valid).toBe(false);
    expect(validateSlashCommand("/rename new title")?.valid).toBe(true);
    expect(validateSlashCommand("/rename   ")?.valid).toBe(false);
    expect(validateSlashCommand("/login extra")?.valid).toBe(false);
    expect(validateSlashCommand("/unknown")?.error).toBe("unknown command: /unknown");
    expect(validateSlashCommand("/model")?.valid).toBe(true);
    expect(validateSlashCommand("/model test-model")?.valid).toBe(true);
    expect(validateSlashCommand("/fork entry-1")?.valid).toBe(true);
    expect(validateSlashCommand("/compact focus")?.valid).toBe(true);
  });

  test("completeCommand 前缀补全与 Tab 接受", () => {
    expect(completeCommand("hello")).toEqual([]);
    expect(completeCommand("/model ")).toEqual([]);
    expect(completeCommand("/co")).toEqual(["/compact"]);
    expect(completeCommand("/e")).toEqual(["/effort", "/export"]);
    expect(completeCommand("/s")).toEqual(["/sessions"]);
    expect(completeCommand("/")).toHaveLength(SLASH_COMMANDS.length);
    expect(applyCompletion("/co")).toBe("/compact ");
    expect(applyCompletion("/e", 1)).toBe("/export ");
    expect(applyCompletion("/zzz")).toBe("/zzz");
  });

  test("commandHelpList 与 exportFileName", () => {
    const help = commandHelpList();
    expect(help).toHaveLength(14);
    expect(help.find((item) => item.name === "inspect")?.usage).toBe("/inspect");
    expect(exportFileName("0190f0e0-0000-7000-8000-000000000001", "jsonl", 0)).toBe(
      "thinking-export-0190f0e0-000-1970-01-01T00-00-00-000Z.jsonl",
    );
    expect(exportFileName("abc", "markdown", 1000)).toEndWith(".md");
  });
});
