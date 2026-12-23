// 在途异步作业登记表（会话 close 收尾用）：login flow / usage fetch /
// queryPiModels(engine:process.exec) / catalog refresh 等 promise 统一登记。
// dispatch close 先 abortAll() 再等 settleAll() 全部落定后才调用 routes.close()，
// 确保会话退出时没有未决原生作业（net/exec/timer）挂在本会话 runtime 上。
export interface InflightEntry {
  settled: Promise<void>;
  abort?: () => void;
}

const active = new Set<InflightEntry>();

/**
 * 登记一个在途 promise（可选 abort 回调）。返回原 promise（方便调用方继续链式处理）；
 * 落定（resolve/reject）后自动出表。
 */
export function register<T>(promise: Promise<T>, abort?: () => void): Promise<T> {
  const entry: InflightEntry = {
    settled: promise.then(
      () => undefined,
      () => undefined,
    ),
    ...(abort !== undefined ? { abort } : {}),
  };
  active.add(entry);
  void entry.settled.then(() => {
    active.delete(entry);
  });
  return promise;
}

/** 当前在途作业数（测试/观测用）。 */
export function inflightCount(): number {
  return active.size;
}

/** 取消全部在途作业（同步触发 abort；幂等；单个失败不阻断其它作业）。 */
export function abortAll(): void {
  for (const entry of [...active]) {
    try {
      entry.abort?.();
    } catch {
      // abort 回调异常不影响其它在途作业取消
    }
  }
}

/** 等待全部在途作业 settle（等待期间新登记的作业也一并等待；有界防病态自增生）。 */
export async function settleAll(): Promise<void> {
  for (let i = 0; i < 16 && active.size > 0; i++) {
    const snapshot = [...active];
    await Promise.all(snapshot.map((entry) => entry.settled));
  }
}

/** 取消并等待全部在途作业 settle（dispatch close 收尾用）。 */
export async function abortAndSettleAll(): Promise<void> {
  abortAll();
  await settleAll();
}