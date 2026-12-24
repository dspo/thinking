// TUI 单实例锁：同一 sessionsRoot 只允许一个 TUI 进程运行。
// 原因：Host runtime 线程会 pump sessionsRoot 下的全部会话；多个进程共享 root 会
// 互相抢占任务、混用各自启动时加载的扩展版本，并把事件推给另一进程的 TUI。
import {
  mkdirSync,
  openSync,
  closeSync,
  readFileSync,
  unlinkSync,
  writeFileSync,
} from "node:fs";
import { join } from "node:path";

export interface TuiInstanceLock {
  path: string;
  pid: number;
  release(): void;
}

function alive(pid: number): boolean {
  if (!Number.isInteger(pid) || pid <= 0) return false;
  try {
    process.kill(pid, 0);
    return true;
  } catch (error) {
    const code = (error as { code?: unknown } | null)?.code;
    // EPERM = 进程存在但无权 signal；ESRCH = 不存在。
    return code === "EPERM";
  }
}

function readPid(path: string): number {
  try {
    const raw = readFileSync(path, "utf8").trim();
    if (raw === "") return 0;
    try {
      const parsed = JSON.parse(raw) as { pid?: unknown };
      return typeof parsed.pid === "number" ? Math.floor(parsed.pid) : 0;
    } catch {
      const direct = Number.parseInt(raw, 10);
      return Number.isFinite(direct) ? direct : 0;
    }
  } catch {
    return 0;
  }
}

export function lockPathFor(sessionsRoot: string): string {
  return join(sessionsRoot, ".thinking-tui.lock");
}

/**
 * 获取 sessionsRoot 的 TUI 实例锁。
 * 已存在且持有进程存活 → 抛出带 PID 的可读错误（fail-closed，不启动第二个 Host）；
 * 旧锁文件（进程已不存在/损坏）自动清理后重试。
 */
export function acquireTuiInstanceLock(sessionsRoot: string, pid = process.pid): TuiInstanceLock {
  mkdirSync(sessionsRoot, { recursive: true });
  const path = lockPathFor(sessionsRoot);
  let owned = false;
  for (let attempt = 0; attempt < 5; attempt += 1) {
    try {
      const fd = openSync(path, "wx", 0o600);
      try {
        writeFileSync(fd, JSON.stringify({ pid, startedAt: Date.now() }) + "\n", "utf8");
      } finally {
        closeSync(fd);
      }
      owned = true;
      break;
    } catch (error) {
      const code = (error as { code?: unknown } | null)?.code;
      if (code !== "EEXIST") throw error;
      const holder = readPid(path);
      if (holder > 0 && alive(holder)) {
        throw new Error(
          `另一个 Thinking TUI 正在使用 sessions root（pid ${holder}）；` +
            "请先关闭它，或使用不同的 --sessions-root",
        );
      }
      // 同进程重入/陈旧锁文件：清理后重试。
      try {
        unlinkSync(path);
      } catch {
        // 另一个竞争者已清理；继续重试。
      }
    }
  }
  if (!owned) {
    throw new Error(`无法获取 TUI 实例锁：${path}`);
  }
  const release = (): void => {
    if (!owned) return;
    owned = false;
    if (readPid(path) === pid) {
      try {
        unlinkSync(path);
      } catch {
        // 清理失败留给陈旧锁检测。
      }
    }
  };
  return { path, pid, release };
}
