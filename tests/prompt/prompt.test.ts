import { describe, expect, test } from "bun:test";
import {
  buildAddendumSection,
  buildEnvironmentSection,
  buildToolsSection,
  CONTEXT_MANAGEMENT_SECTION_TEXT,
  DISCIPLINE_SECTION_TEXT,
  FINISHING_SECTION_TEXT,
  HARNESS_SECTION_TEXT,
  PREAMBLE_TEXT,
  PROJECT_INSTRUCTIONS_PREAMBLE_LINE,
} from "../../extensions/instructions/src/sections.ts";
import {
  formatProjectContextSection,
  formatProjectReinjection,
  truncateUtf8Bytes,
  TRUNCATED_NOTICE,
} from "../../extensions/instructions/src/project_context.ts";
import { formatSkillsSection } from "../../extensions/skills/src/skills.ts";
import { computeToolDeltas, stableJson, type PromptToolState } from "../../extensions/generation/src/tool_delta.ts";

describe("prompt sections", () => {
  test("九段原文常量与冻结首句", () => {
    expect(PREAMBLE_TEXT.startsWith("You are a thinking assistant working inside Thinking")).toBe(true);
    expect(HARNESS_SECTION_TEXT.startsWith("# Harness\n\n")).toBe(true);
    expect(DISCIPLINE_SECTION_TEXT.startsWith("# Discipline\n\n")).toBe(true);
    expect(FINISHING_SECTION_TEXT.startsWith("# Finishing\n\n")).toBe(true);
    expect(CONTEXT_MANAGEMENT_SECTION_TEXT.startsWith("# Context management\n\n")).toBe(true);
    expect(PROJECT_INSTRUCTIONS_PREAMBLE_LINE).toBe(
      "Codebase and user instructions are shown below. Adhere to them closely; where they conflict with default behavior, they take precedence.",
    );
  });

  test("tools 段：curated 优先、首句截断、无工具整段省略", () => {
    expect(buildToolsSection([])).toBeUndefined();
    const text = buildToolsSection([
      { name: "Read", description: "unused description." },
      { name: "CustomTool", description: "First sentence here. Second ignored." },
      { name: "NoDot", description: "  Plain description  " },
    ]);
    expect(text?.startsWith("# Tools\n\n")).toBe(true);
    expect(text).toContain("- Read: Read a file (numbered lines, head-contiguous truncation with a resume offset).");
    expect(text).toContain("- CustomTool: First sentence here");
    expect(text).not.toContain("Second ignored");
    expect(text).toContain("- NoDot: Plain description");
    expect(text?.endsWith("Additional tools may be available.")).toBe(true);
  });

  test("environment 省略规则", () => {
    expect(buildEnvironmentSection({}, {})).toBeUndefined();
    const text = buildEnvironmentSection(
      { cwd: "/repo", projectRoot: "/repo", projectDirs: ["/a", "/b"] },
      { platform: "darwin", shell: "/bin/zsh" },
    );
    expect(text).toBe(
      "# Environment\n\n- cwd: /repo\n- project root: /repo\n- project directories:\n  - /a\n  - /b\n- platform: darwin\n- shell: /bin/zsh",
    );
    expect(buildEnvironmentSection({ cwd: "" }, { shell: "/bin/sh" })).toBe("# Environment\n\n- shell: /bin/sh");
  });

  test("addendum 空/空白省略", () => {
    expect(buildAddendumSection({ systemPromptAppend: "   " })).toBeUndefined();
    expect(buildAddendumSection({ systemPromptAppend: "  Extra rule  " })).toBe("Extra rule");
  });
});

describe("project context", () => {
  test("32KiB UTF-8 截断保留代理对并附提示", () => {
    const ascii = truncateUtf8Bytes("a".repeat(40000), 32768);
    expect(ascii.truncated).toBe(true);
    expect(ascii.text.length).toBe(32768 + TRUNCATED_NOTICE.length);
    expect(ascii.text.endsWith(TRUNCATED_NOTICE)).toBe(true);
    const emoji = "😀".repeat(10000); // 4 bytes each, 40k bytes
    const cut = truncateUtf8Bytes(emoji, 32768);
    expect(cut.truncated).toBe(true);
    expect(cut.text.endsWith(TRUNCATED_NOTICE)).toBe(true);
    const body = cut.text.slice(0, cut.text.length - TRUNCATED_NOTICE.length);
    expect(body.length % 2).toBe(0);
    expect([...body].every((c) => c === "😀")).toBe(true);
    expect(truncateUtf8Bytes("short", 32768).truncated).toBe(false);
  });

  test("project_context 与重注入块格式", () => {
    const files = [{ path: "/r/AGENTS.md", content: "rule" }];
    expect(formatProjectContextSection([])).toBeUndefined();
    expect(formatProjectContextSection(files)).toBe(
      `# Project instructions\n\n${PROJECT_INSTRUCTIONS_PREAMBLE_LINE}\n\n<project_instructions path="/r/AGENTS.md">\nrule\n</project_instructions>`,
    );
    expect(formatProjectReinjection(files)).toContain('<harness type="project_instructions">');
    expect(formatProjectReinjection(files)).toContain("<project_instructions path=\"/r/AGENTS.md\">\nrule\n</project_instructions>");
  });
});

describe("skills format", () => {
  test("skill 头与截断注记", () => {
    expect(formatSkillsSection([])).toBeUndefined();
    const one = formatSkillsSection([{ name: "alpha", description: "Alpha skill", body: "Do alpha." }]);
    expect(one).toBe("# Skill: alpha\nAlpha skill\n\nDo alpha.");
    const many = Array.from({ length: 33 }, (_, i) => ({
      name: `s${String(i).padStart(2, "0")}`,
      description: "",
      body: "x",
    }));
    const capped = formatSkillsSection(many);
    expect(capped).toContain("# Skill: s31");
    expect(capped).not.toContain("# Skill: s32");
    expect(capped).toContain("skills truncated: 1 omitted");
  });
});

describe("tool delta", () => {
  function tool(name: string, hash: string): PromptToolState {
    return {
      name,
      origin: "test",
      description: name,
      parameters: { type: "object" },
      requires: [],
      readOnly: true,
      requiresApproval: false,
      replayClass: "pure",
      hash,
    };
  }

  test("增加/删除只生成 delta 块，稳定 JSON 排序对象键", () => {
    const initial = { A: "h1", B: "h2" };
    expect(computeToolDeltas(initial, [tool("A", "h1"), tool("B", "h2")]).blocks).toEqual([]);
    const removed = computeToolDeltas(initial, [tool("A", "h1")]);
    expect(removed.knownTools).toEqual({ A: "h1" });
    expect(removed.blocks).toEqual([{ type: "tool_removal", names: ["B"] }]);
    const added = computeToolDeltas(initial, [tool("A", "h1"), tool("C", "h3")]);
    expect(added.knownTools).toEqual({ A: "h1", C: "h3" });
    expect(added.blocks).toEqual([
      { type: "tool_removal", names: ["B"] },
      { type: "tool_addition", tools: [{ name: "C", description: "C", parameters: { type: "object" }, requires: [], readOnly: true, requiresApproval: false, replayClass: "pure" }] },
    ]);
    expect(stableJson({ b: 1, a: { d: 2, c: 3 } })).toBe('{"a":{"c":3,"d":2},"b":1}');
  });
});
