// 路由级鉴权/请求头辅助（agent / subagent / mcp / warming 共用同一解析口径）。
// - credential 引用优先：请求时经 auth_store 现取 key（token 刷新无需重建 route）；
//   无 credential 时回落 route.apiKey / cfg.apiKey（既有行为零变化）。
// - sessionHeader：x-opencode-session = sha256(sessionPath).slice(0,32)（同会话 resume 稳定）。
import { sha256 } from "engine:crypto";
import type { ModelRoute } from "../../router.js";
import { getCredential } from "./auth_store.js";

/** 会话稳定 id：sessionPath 的 sha256 前 32 hex（同一会话跨 resume 不变）。 */
export function opencodeSessionId(sessionPath: string): string {
  return sha256(sessionPath).slice(0, 32);
}

/** 解析 route 当前可用 key：credential 引用优先，其次 route.apiKey / fallbackKey。 */
export function resolveRouteApiKey(route: ModelRoute, fallbackKey: string): string {
  if (route.credential !== undefined && route.credential !== "") {
    const cred = getCredential(route.credential);
    if (cred !== null && cred !== "") return cred;
    // 显式 credential 路由不回落到全局 cfg.apiKey（避免把别的 provider 的 key 发出去）。
    return route.apiKey ?? "";
  }
  return route.apiKey || fallbackKey || "";
}

export interface RouteWireHeaderOptions {
  auth?: "api-key" | "bearer";
  headers?: string[];
}

/** route 的 wire 头选项：auth + 静态 headers +（可选）x-opencode-session 动态头。 */
export function routeWireOptions(
  route: ModelRoute,
  sessionPath?: string,
): RouteWireHeaderOptions {
  const headers: string[] = route.headers !== undefined ? [...route.headers] : [];
  if (route.sessionHeader === true && sessionPath !== undefined && sessionPath !== "") {
    headers.push("x-opencode-session: " + opencodeSessionId(sessionPath));
  }
  const options: RouteWireHeaderOptions = {};
  if (route.auth !== undefined) options.auth = route.auth;
  if (headers.length > 0) options.headers = headers;
  return options;
}