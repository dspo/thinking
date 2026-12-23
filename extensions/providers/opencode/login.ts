// OpenCode device flow 编排（login_select）：
//   deviceAuthorize → emit login{state:"code"} → pollDeviceToken → fetchUser/fetchOrgs
//   → 写 auth_store（oauth，保留未知字段）→ emit login{state:"success"}
//   → 自动刷新目录 + 拉一次用量（各自 best-effort）。
// 失败 emit login{state:"error", provider, error}；用户取消 / 新登录覆盖 emit
// login{state:"cancelled", provider}。异步执行不阻塞命令处理；不发任何密钥材料到事件流。
import { createAbortController, emit, now } from "engine:runtime";
import type { AbortController } from "engine:runtime";
import {
  consoleBaseUrl,
  deviceAuthorize,
  fetchOrgs,
  fetchUser,
  isAbortError,
  pickPrimaryOrg,
  pollDeviceToken,
} from "./console.js";
import type { ConsoleOrg, ConsoleUser } from "./console.js";
import { saveOAuthCredential } from "./auth_store.js";
import { refreshCatalogAndEmitModels } from "./catalog.js";
import { refreshGoUsageAndEmit } from "./usage.js";
import { register } from "../inflight.js";

interface ActiveLogin {
  provider: string;
  controller: AbortController;
  cancelled: boolean;
}

let activeLogin: ActiveLogin | null = null;

function errorMessage(e: unknown): string {
  if (!(e instanceof Error)) return String(e);
  const code = (e as { code?: unknown }).code;
  if (typeof code === "string" && code !== "") return code;
  return e.message;
}

function abortWasRequested(active: ActiveLogin): boolean {
  return active.cancelled || activeLogin !== active || active.controller.signal.aborted;
}

/**
 * 取消在途 device flow（幂等）。在途 flow 存在时置 cancelled 并 emit
 * login{state:"cancelled", provider}；无在途 flow → false（不 emit）。
 */
export function cancelLogin(): boolean {
  const active = activeLogin;
  if (active === null) return false;
  activeLogin = null;
  active.cancelled = true;
  try {
    active.controller.abort();
  } catch {
    // abort 幂等；失败不覆盖 cancelled 语义
  }
  emit("login", { state: "cancelled", provider: active.provider });
  return true;
}

export function isLoginInProgress(): boolean {
  return activeLogin !== null;
}

async function runDeviceLogin(active: ActiveLogin): Promise<void> {
  const provider = active.provider;
  const signal = active.controller.signal;
  try {
    const base = consoleBaseUrl();
    const code = await deviceAuthorize({ baseUrl: base, signal });
    if (abortWasRequested(active)) return;
    const expiresAt = now() + code.expiresIn * 1000;
    emit("login", {
      state: "code",
      provider,
      userCode: code.userCode,
      verificationUri: code.verificationUriComplete || code.verificationUri,
      expiresAt,
    });
    const grant = await pollDeviceToken(code.deviceCode, {
      baseUrl: base,
      intervalMs: code.interval * 1000,
      expiresAt,
      signal,
    });
    if (abortWasRequested(active)) return;
    const expires = now() + grant.expiresIn * 1000;

    let user: ConsoleUser | null = null;
    try {
      user = await fetchUser(grant.accessToken, { baseUrl: base, signal });
    } catch (e) {
      if (isAbortError(e) || abortWasRequested(active)) return;
    }
    if (abortWasRequested(active)) return;
    let orgs: ConsoleOrg[] = [];
    try {
      orgs = await fetchOrgs(grant.accessToken, { baseUrl: base, signal });
    } catch (e) {
      if (isAbortError(e) || abortWasRequested(active)) return;
    }
    if (abortWasRequested(active)) return;
    const org = pickPrimaryOrg(orgs);

    saveOAuthCredential(provider, {
      access: grant.accessToken,
      refresh: grant.refreshToken,
      expires,
      ...(user !== null && user.id !== "" ? { accountId: user.id } : {}),
      ...(user !== null && user.email !== "" ? { email: user.email } : {}),
      ...(org !== null && org.id !== "" ? { orgId: org.id } : {}),
      ...(org !== null && org.name !== "" ? { orgName: org.name } : {}),
      server: base,
    });
    if (abortWasRequested(active)) return;
    emit("login", {
      state: "success",
      provider,
      email: user !== null ? user.email : "",
      orgName: org !== null ? org.name : "",
    });
    // 登录已成功落盘：流程不再可取消（后续目录/用量刷新是 best-effort 收尾）。
    if (activeLogin === active) activeLogin = null;

    try {
      // 登录成功：目录刷新完成后 emit models（带当前 selected 的 current 标记）。
      await refreshCatalogAndEmitModels({ signal });
    } catch {
      // 目录刷新失败不改变登录成功事实（后续 get_models 会再触发刷新）
    }
    if (provider === "opencode-go") {
      try {
        await refreshGoUsageAndEmit({ providerId: provider, signal });
      } catch {
        // 用量是观测面，失败不覆盖登录成功
      }
    }
  } catch (e) {
    if (abortWasRequested(active)) return;
    emit("login", { state: "error", provider, error: errorMessage(e) });
  } finally {
    if (activeLogin === active) activeLogin = null;
  }
}

/**
 * 启动 device flow（异步、不阻塞调用方）。已有在途 flow 时先取消（emit cancelled）
 * 再启动新 flow；产生 code/success/error/cancelled 事件见文件头。
 */
export function startDeviceLogin(provider: string): void {
  if (activeLogin !== null) cancelLogin();
  const controller = createAbortController();
  const active: ActiveLogin = { provider, controller, cancelled: false };
  activeLogin = active;
  const promise = runDeviceLogin(active);
  register(promise, () => {
    try {
      controller.abort();
    } catch {
      // abort 幂等；失败不覆盖在途登记语义
    }
  });
}