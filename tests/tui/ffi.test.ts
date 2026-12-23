import { describe, expect, test } from "bun:test";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { CapiClient, findThinkingLibrary, thinkingVersion } from "../../tui/src/ffi.ts";
import { parseTuiArgs } from "../../tui/src/main.tsx";

const libPath = findThinkingLibrary();

describe("tui ffi and cli args", () => {
  test("parseTuiArgs 支持全局参数与等号形式", () => {
    const options = parseTuiArgs([
      "--sessions-root=/tmp/sessions",
      "--lib",
      "/tmp/libthinking_c.dylib",
      "--model",
      "mock-model",
      "--provider",
      "mock",
      "--cwd",
      "/tmp/work",
      "--poll-ms",
      "50",
    ]);
    expect(options.sessionsRoot).toBe("/tmp/sessions");
    expect(options.lib).toBe("/tmp/libthinking_c.dylib");
    expect(options.model).toBe("mock-model");
    expect(options.provider).toBe("mock");
    expect(options.cwd).toBe("/tmp/work");
    expect(options.pollMs).toBe(50);
  });

  test.skipIf(libPath === null)("C ABI ffi smoke：new/submit/poll/query/close", () => {
    const root = mkdtempSync(join(tmpdir(), "thinking-tui-ffi-"));
    const client = new CapiClient({ sessionsRoot: root }, libPath ?? undefined);
    try {
      expect(thinkingVersion(libPath ?? undefined)).toMatch(/^\d+\.\d+\.\d+$/);
      const listed = client.submit({ id: 1, cmd: "listSessions" });
      expect(listed.ok).toBe(true);
      expect(Array.isArray(listed.result?.sessions)).toBe(true);

      const created = client.submit({
        id: 2,
        cmd: "createSession",
        cwd: root,
        title: "TUI Fixture",
      });
      expect(created.ok).toBe(true);
      const sessionId = created.result?.sessionId;
      expect(typeof sessionId).toBe("string");
      if (typeof sessionId !== "string") return;

      const opened = client.submit({ id: 3, cmd: "openView", session: sessionId });
      expect(opened.ok).toBe(true);
      expect(typeof opened.result?.viewId).toBe("string");
      expect(Array.isArray(opened.result?.entries)).toBe(true);

      const wake = client.query({ session: sessionId });
      expect(wake.active).toBe(false);
      expect(client.poll(8, 0)).toEqual([]);
    } finally {
      client.close();
      client.close();
      rmSync(root, { recursive: true, force: true });
    }
  });
});
