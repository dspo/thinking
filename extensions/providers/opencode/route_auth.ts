// 路由级鉴权/请求头辅助（agent / subagent / mcp / warming 共用同一解析口径）。
// - credential 引用优先：请求时经 auth_store 现取 key（token 刷新无需重建 route）；
//   无 credential 时回落 route.apiKey / cfg.apiKey（既有行为零变化）。
// - sessionHeader：x-opencode-session = sha256(sessionPath).slice(0,32)（同会话 resume 稳定）。
// - workspaceHeader（OpenCode Go）：x-opencode-org-id = 凭证 metadata.orgID（缺头推理 403
//   "Workspace selection is required"；与 usage 端点同源口径，OAuth 凭证才有 orgID）。
import { sha256 } from "engine:crypto";
import type { ModelRoute } from "../../router.js";
import { readCredentialEntry, type AuthEntry } from "./auth_store.js";

/** 会话稳定 id：sessionPath 的 sha256 前 32 hex（同一会话跨 resume 不变）。 */
export function opencodeSessionId(sessionPath: string): string {
  return sha256(sessionPath).slice(0, 32);
}

/** 从已读取的凭证条目解析 key（credential 引用优先，缺失时回落 route.apiKey）。 */
export function resolveRouteApiKeyFromEntry(
  route: ModelRoute,
  fallbackKey: string,
  entry: AuthEntry | null,
): string {
  if (route.credential !== undefined && route.credential !== "") {
    if (entry !== null) {
      if (entry.type === "oauth" && typeof entry.access === "string" && entry.access !== "") {
        return entry.access;
      }
      if (entry.type === "api" && typeof entry.key === "string" && entry.key !== "") {
        return entry.key;
      }
    }
    // 显式 credential 路由不回落到全局 cfg.apiKey（避免把别的 provider 的 key 发出去）。
    return route.apiKey ?? "";
  }
  return route.apiKey || fallbackKey || "";
}

/** 解析 route 当前可用 key：credential 引用优先，其次 route.apiKey / fallbackKey。 */
export function resolveRouteApiKey(route: ModelRoute, fallbackKey: string): string {
  if (route.credential !== undefined && route.credential !== "") {
    return resolveRouteApiKeyFromEntry(route, fallbackKey, readCredentialEntry(route.credential));
  }
  return route.apiKey || fallbackKey || "";
}

export interface RouteWireHeaderOptions {
  auth?: "api-key" | "bearer";
  headers?: string[];
}

/** route 的 wire 头选项：auth + 静态 headers +（可选）x-opencode-session / org 动态头。 */
export function routeWireOptions(
  route: ModelRoute,
  sessionPath?: string,
  credentialEntry?: AuthEntry | null,
): RouteWireHeaderOptions {
  const headers: string[] = route.headers !== undefined ? [...route.headers] : [];
  if (route.sessionHeader === true && sessionPath !== undefined && sessionPath !== "") {
    headers.push("x-opencode-session: " + opencodeSessionId(sessionPath));
  }
  if (route.credential !== undefined && route.credential !== "") {
    const entry =
      credentialEntry !== undefined ? credentialEntry : readCredentialEntry(route.credential);
    const orgId = entry !== null && typeof entry.orgId === "string" ? entry.orgId.trim() : "";
    const hasOrgHeader = headers.some((header) =>
      header.toLowerCase().startsWith("x-opencode-org-id:"),
    );
    if (orgId !== "" && !hasOrgHeader) {
      headers.push("x-opencode-org-id: " + orgId);
    }
  }
  const options: RouteWireHeaderOptions = {};
  if (route.auth !== undefined) options.auth = route.auth;
  if (headers.length > 0) options.headers = headers;
  return options;
}