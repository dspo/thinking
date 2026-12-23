import { describe, expect, test } from "bun:test";
import {
  AUTOCOMPACT_BUFFER_TOKENS,
  autoCompactThreshold,
  DEFAULT_OUTPUT_RESERVE_TOKENS,
  isUsableContextUsage,
  MAX_COMPACTION_CONSECUTIVE_FAILURES,
  MAX_CONSECUTIVE_RAPID_REFILLS,
  microcompactThreshold,
  MIN_OUTPUT_RESERVE_TOKENS,
  outputReserveTokens,
} from "../../extensions/compaction/src/policy.ts";
import { CLEARED_TOOL_RESULT_TEXT, planMicrocompact } from "../../extensions/compaction/src/microcompact.ts";

describe("compaction policy", () => {
  test("常量冻结值", () => {
    expect(AUTOCOMPACT_BUFFER_TOKENS).toBe(13000);
    expect(DEFAULT_OUTPUT_RESERVE_TOKENS).toBe(32000);
    expect(MIN_OUTPUT_RESERVE_TOKENS).toBe(21000);
    expect(MAX_COMPACTION_CONSECUTIVE_FAILURES).toBe(3);
    expect(MAX_CONSECUTIVE_RAPID_REFILLS).toBe(3);
  });

  test("isUsableContextUsage 边界", () => {
    expect(isUsableContextUsage({ input: 10, cacheRead: 5 })).toBe(true);
    expect(isUsableContextUsage({ input: 0, cacheRead: 0 })).toBe(false);
    expect(isUsableContextUsage({ input: 1 })).toBe(false);
    expect(isUsableContextUsage({ input: Number.NaN, cacheRead: 5 })).toBe(false);
    expect(isUsableContextUsage(null)).toBe(false);
  });

  test("outputReserveTokens 窗口比例与 21K/32K 夹紧", () => {
    expect(outputReserveTokens(100000)).toBe(21000);
    expect(outputReserveTokens(500000)).toBe(32000);
    expect(outputReserveTokens(500000, 25000)).toBe(25000);
    expect(outputReserveTokens(200000, 64000)).toBe(21000);
    expect(outputReserveTokens(1000000, 64000)).toBe(64000);
  });

  test("autoCompactThreshold 与 microcompactThreshold 公式", () => {
    expect(autoCompactThreshold(200000)).toBe(200000 - 21000 - 13000);
    expect(autoCompactThreshold(500000)).toBe(500000 - 32000 - 13000);
    expect(autoCompactThreshold(200000, { reserveTokens: 40000 })).toBe(200000 - 40000 - 13000);
    expect(autoCompactThreshold(10000)).toBe(0);
    expect(microcompactThreshold(166000)).toBe(Math.floor(166000 * 0.9));
    expect(microcompactThreshold(1000)).toBe(0);
    expect(microcompactThreshold(0)).toBe(0);
  });
});

describe("microcompact plan", () => {
  function toolGroup(index: number, content: unknown, isError = false): unknown[] {
    return [
      {
        id: `a-${index}`,
        kind: "assistant",
        body: { message: { role: "assistant", content: [{ type: "tool_use", id: `c-${index}`, name: "Read", input: {} }] } },
      },
      {
        id: `r-${index}`,
        kind: "tool_result",
        body: { toolUseId: `c-${index}`, name: "Read", content, isError },
      },
    ];
  }

  test("保留最近 5 组、保护 error 与媒体、256 门槛全有全无", () => {
    const entries = [
      ...toolGroup(0, "E".repeat(4000), true),
      ...toolGroup(1, [{ type: "image", data: "x", mimeType: "image/png" }]),
      ...toolGroup(2, "P".repeat(4000)),
      ...toolGroup(3, "Q".repeat(4000)),
      ...toolGroup(4, "R".repeat(100)),
      ...toolGroup(5, "S".repeat(100)),
      ...toolGroup(6, "T".repeat(100)),
      ...toolGroup(7, "U".repeat(100)),
      ...toolGroup(8, "V".repeat(100)),
    ];
    const plan = planMicrocompact(entries as never, new Set());
    expect(plan.groupCount).toBe(9);
    expect(plan.keptGroups).toBe(5);
    expect(plan.targets).toEqual(["r-2", "r-3"]);
    expect(plan.edits).toEqual([
      { target: "r-2", replacement: CLEARED_TOOL_RESULT_TEXT },
      { target: "r-3", replacement: CLEARED_TOOL_RESULT_TEXT },
    ]);
    expect(plan.savingsTokens).toBeGreaterThanOrEqual(256);
    const edited = planMicrocompact(entries as never, new Set(["r-2", "r-3"]));
    expect(edited.targets).toEqual([]);
    expect(edited.savingsTokens).toBe(0);
  });

  test("节省不足 256 全有全无不编辑", () => {
    const entries = [
      ...toolGroup(0, "x".repeat(200)),
      ...toolGroup(1, "a"),
      ...toolGroup(2, "b"),
      ...toolGroup(3, "c"),
      ...toolGroup(4, "d"),
      ...toolGroup(5, "e"),
    ];
    const plan = planMicrocompact(entries as never, new Set());
    expect(plan.targets).toEqual([]);
    expect(plan.edits).toEqual([]);
  });
});
