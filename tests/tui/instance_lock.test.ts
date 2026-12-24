import { describe, expect, test } from "bun:test";
import { existsSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import {
  acquireTuiInstanceLock,
  lockPathFor,
} from "../../tui/src/instance_lock.ts";

describe("tui instance lock", () => {
  test("同一 sessionsRoot 第二个 TUI 被拒绝并提示 PID；释放后可重新获取", () => {
    const root = mkdtempSync(join(tmpdir(), "thinking-tui-lock-"));
    try {
      const first = acquireTuiInstanceLock(root, process.pid);
      expect(existsSync(lockPathFor(root))).toBe(true);
      expect(() => acquireTuiInstanceLock(root, process.pid)).toThrow(
        new RegExp(`pid ${process.pid}`),
      );
      first.release();
      expect(existsSync(lockPathFor(root))).toBe(false);
      const second = acquireTuiInstanceLock(root, process.pid);
      second.release();
    } finally {
      rmSync(root, { recursive: true, force: true });
    }
  });

  test("陈旧锁文件（PID 不存在/损坏）自动清理并获取", () => {
    const root = mkdtempSync(join(tmpdir(), "thinking-tui-lock-stale-"));
    try {
      const path = lockPathFor(root);
      writeFileSync(path, JSON.stringify({ pid: 9999999 }), "utf8");
      const lock = acquireTuiInstanceLock(root, process.pid);
      expect(lock.pid).toBe(process.pid);
      lock.release();
      writeFileSync(path, "not-json", "utf8");
      const lock2 = acquireTuiInstanceLock(root, process.pid);
      lock2.release();
    } finally {
      rmSync(root, { recursive: true, force: true });
    }
  });
});
