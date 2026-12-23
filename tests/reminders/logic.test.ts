import { describe, expect, test } from "bun:test";
import {
  buildBudgetReminder,
  buildDoomReminder,
  evaluateReminders,
  initialReminderState,
  type ReminderInputEntry,
} from "../../extensions/reminders/src/logic.ts";

function user(id: string, text: string): ReminderInputEntry {
  return { id, kind: "user", body: { message: { role: "user", content: text } }, seq: 1 };
}

function assistantTool(id: string, callId: string, name: string, input: unknown, seq: number): ReminderInputEntry {
  return {
    id,
    kind: "assistant",
    body: { message: { role: "assistant", content: [{ type: "tool_use", id: callId, name, input }] } },
    seq,
  };
}

describe("reminders logic", () => {
  test("预算线 0.5/0.25/0.1 逐次最深触发且不重复", () => {
    let state = initialReminderState();
    const entries = [user("u1", "hello")];
    const first = evaluateReminders(state, entries, { window: 1000, estimateTokens: 600 });
    expect(first.reminders.map((r) => r.kind)).toEqual(["budget"]);
    expect(first.reminders[0]?.text).toBe(buildBudgetReminder(400, 1000));
    state = first.state;
    const second = evaluateReminders(state, entries, { window: 1000, estimateTokens: 800 });
    expect(second.reminders[0]?.text).toBe(buildBudgetReminder(200, 1000));
    state = second.state;
    const third = evaluateReminders(state, entries, { window: 1000, estimateTokens: 920 });
    expect(third.reminders[0]?.text).toBe(buildBudgetReminder(80, 1000));
    state = third.state;
    const fourth = evaluateReminders(state, entries, { window: 1000, estimateTokens: 930 });
    expect(fourth.reminders).toEqual([]);
    expect(state.budgetTriggered.slice().sort((a, b) => b - a)).toEqual([50, 25, 10]);
  });

  test("真实用户 re-anchor、compaction re-arm、同字节去重、每 turn≤3", () => {
    let state = initialReminderState();
    let entries: ReminderInputEntry[] = [user("u1", "first")];
    const first = evaluateReminders(state, entries, { window: 1000, estimateTokens: 920 });
    state = first.state;
    expect(first.reminders).toHaveLength(1);
    // 下一观测：已触发的 0.1 不再重复，最深未触发线 0.25 触发。
    const again = evaluateReminders(state, entries, { window: 1000, estimateTokens: 930 });
    expect(again.reminders[0]?.text).toBe(buildBudgetReminder(70, 1000));
    expect(again.state.budgetTriggered).toEqual([10, 25]);
    state = again.state;
    // 真实用户输入变化 → budgetTriggered 清空，可再次触发同一线。
    entries = [...entries, user("u2", "second")];
    const reanchored = evaluateReminders(state, entries, { window: 1000, estimateTokens: 930 });
    state = reanchored.state;
    expect(state.budgetTriggered).toEqual([10]);
    expect(reanchored.reminders).toHaveLength(1);
    // compaction → re-arm。
    state = { ...state, budgetTriggered: [50, 25, 10] };
    entries = [...entries, { id: "comp", kind: "compaction", body: { summary: "S", head: "u1" }, seq: 2 }];
    const rearmed = evaluateReminders(state, entries, { window: 1000, estimateTokens: 930 });
    expect(rearmed.state.budgetTriggered).toEqual([10]);
    expect(rearmed.reminders).toHaveLength(1);
    // 每 turn 最多 3 条：直接制造 3 条已用额度。
    const capped = evaluateReminders(
      { ...initialReminderState(), lastRealUserId: "1:x", turnKey: "1:x", warningsThisTurn: 3 },
      [user("u1", "x")],
      { window: 1000, estimateTokens: 950 },
    );
    expect(capped.reminders).toEqual([]);
  });

  test("doom 单签名连续 3 批警告一次，断档/用户输入后可再触发", () => {
    let state = initialReminderState();
    const entries: ReminderInputEntry[] = [user("u1", "go")];
    const step = (batch: number, name = "Read", input: unknown = { path: "/a" }) => {
      entries.push(assistantTool(`a${batch}`, `c${batch}`, name, input, batch + 1));
      const result = evaluateReminders(state, entries, { window: 100000, estimateTokens: 10 });
      state = result.state;
      return result;
    };
    expect(step(1).reminders).toEqual([]);
    expect(step(2).reminders).toEqual([]);
    const third = step(3);
    expect(third.reminders).toEqual([{ kind: "doom", text: buildDoomReminder("Read", 3) }]);
    expect(third.events).toEqual([
      { type: "doom_loop", payload: { signature: 'Read:{"path":"/a"}', streak: 3, tool: "Read" } },
    ]);
    const fourth = step(4);
    expect(fourth.reminders).toEqual([]);
    expect(fourth.events).toEqual([]);
    // 空批（无工具 assistant）清零所有 streak。
    entries.push({ id: "final", kind: "assistant", body: { message: { role: "assistant", content: [{ type: "text", text: "done" }] } }, seq: 10 });
    state = evaluateReminders(state, entries, { window: 100000, estimateTokens: 10 }).state;
    expect(state.doomStreaks).toEqual({});
    // 新用户输入 re-anchor 后可重新触发（warningsThisTurn 也应重置）。
    entries.push(user("u2", "again"));
    state = evaluateReminders(state, entries, { window: 100000, estimateTokens: 10 }).state;
    expect(step(5).reminders).toEqual([]);
    expect(step(6).reminders).toEqual([]);
    const retrigger = step(7);
    expect(retrigger.reminders).toEqual([{ kind: "doom", text: buildDoomReminder("Read", 3) }]);
    // 断档签名（不同 args）不延续。
    const breakStep = step(8, "Read", { path: "/b" });
    expect(breakStep.reminders).toEqual([]);
    expect(breakStep.events).toEqual([]);
    // replay 同一状态/entries 不重复注入。
    const replay = evaluateReminders(state, entries, { window: 100000, estimateTokens: 10 });
    expect(replay.reminders).toEqual([]);
    expect(replay.events).toEqual([]);
  });

  test("同批同签名只计一次", () => {
    let state = initialReminderState();
    const entries: ReminderInputEntry[] = [user("u1", "go")];
    for (let i = 0; i < 3; i += 1) {
      entries.push({
        id: `dup${i}`,
        kind: "assistant",
        body: {
          message: {
            role: "assistant",
            content: [
              { type: "tool_use", id: `a${i}`, name: "Read", input: { path: "/a" } },
              { type: "tool_use", id: `b${i}`, name: "Read", input: { path: "/a" } },
            ],
          },
        },
        seq: i + 1,
      });
      const result = evaluateReminders(state, entries, { window: 100000, estimateTokens: 10 });
      state = result.state;
      if (i < 2) expect(result.reminders).toEqual([]);
      else {
        expect(result.reminders).toHaveLength(1);
        expect(result.events[0]?.payload.streak).toBe(3);
      }
    }
  });
});
