// providers-opencode 接线：命令处理器、目录缓存路由解析、鉴权头与 401 强制刷新辅助。
import {
  loadThinkingRoutesSync,
  refreshCatalogAndEmitModels,
} from "./catalog.ts";
import { loadRouterState, parseRoutes } from "../../router.ts";
import type { ModelRoute } from "../../router.ts";
import {
  ensureFresh,
  getCredential,
  hasCredential,
  readCredentialEntry,
  saveApiCredential,
} from "./auth_store.ts";
import { listLoginProviders, findLoginProvider } from "./registry.ts";
import { cancelLogin, startDeviceLogin } from "./login.ts";
import { refreshGoUsageAndEmit, maybeRefreshGoUsageAfterAgentEnd } from "./usage.ts";
import {
  resolveRouteApiKeyFromEntry,
  routeWireOptions,
} from "./route_auth.ts";
import { settleAll } from "../inflight.ts";

function cfg(): Record<string, string | undefined> {
  return (globalThis as { __config?: Record<string, string | undefined> }).__config ?? {};
}

function stringArg(args: Record<string, unknown>, key: string): string {
  const value = args[key];
  return typeof value === "string" ? value.trim() : "";
}

function asRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === "object" && !Array.isArray(value)
    ? (value as Record<string, unknown>)
    : {};
}

export interface ResolvedOpenCodeRoute {
  key: string;
  route: ModelRoute;
  url: string;
  headers: string[];
  provider: string;
  credential: string;
  missingCredential: boolean;
}

function routeEndpoint(wire: string, baseUrl: string): string {
  let url = baseUrl.replace(/\/+$/, "");
  if (url === "") return "";
  if (wire === "anthropic-messages" && !url.endsWith("/messages")) url += "/messages";
  else if (wire === "openai-completions" && !url.endsWith("/chat/completions")) {
    url += "/chat/completions";
  } else if (wire === "openai-responses" && !url.endsWith("/responses")) url += "/responses";
  return url;
}

export function resolveOpenCodeRoute(
  modelName: string,
  sessionPath: string,
): ResolvedOpenCodeRoute | null {
  if (modelName === "") return null;
  let route: ModelRoute | undefined;
  try {
    route = loadThinkingRoutesSync()[modelName];
  } catch {
    route = undefined;
  }
  if (route === undefined) {
    try {
      const virtual = parseRoutes(cfg().virtualModels);
      route = virtual[modelName];
    } catch {
      route = undefined;
    }
  }
  if (route === undefined) return null;
  const wire = route.wire ?? "anthropic-messages";
  const baseUrl = route.baseUrl ?? "";
  const url = routeEndpoint(wire, baseUrl);
  if (url === "") return null;
  const fallbackKey = cfg().apiKey ?? "";
  const credential = route.credential ?? "";
  const credentialEntry = credential !== "" ? readCredentialEntry(credential) : null;
  const key = resolveRouteApiKeyFromEntry(route, fallbackKey, credentialEntry);
  const missingCredential = credential !== "" && key === "";
  const wireOptions = routeWireOptions(route, sessionPath, credentialEntry);
  const headers = ["content-type: application/json"];
  for (const header of wireOptions.headers ?? []) headers.push(header);
  if (key !== "") {
    if (wireOptions.auth === "api-key") headers.push("x-api-key: " + key);
    else if (wireOptions.auth === "bearer") headers.push("authorization: Bearer " + key);
    else if (route.auth === "api-key") headers.push("x-api-key: " + key);
    else headers.push("authorization: Bearer " + key);
  }
  const provider = credential !== ""
    ? credential
    : modelName.startsWith("opencode-go/")
      ? "opencode-go"
      : "opencode";
  return {
    key: modelName,
    route,
    url,
    headers,
    provider,
    credential,
    missingCredential,
  };
}

export async function refreshOpenCodeCredential(providerId: string): Promise<boolean> {
  if (providerId === "") return false;
  try {
    const key = await ensureFresh(providerId, { force: true });
    return key !== null && key !== "";
  } catch {
    return false;
  }
}

export async function maybeRefreshGoUsageAfterRun(credential: string, model: string): Promise<void> {
  if (credential !== "opencode-go" || !hasCredential("opencode-go")) return;
  const route: ModelRoute = { model, credential };
  try {
    await maybeRefreshGoUsageAfterAgentEnd(route);
  } catch {
    // 用量观测失败不阻断 run 收尾
  }
}

export async function loginCommand(
  ctx: StepCtx,
  _args: unknown,
): Promise<{ result?: unknown }> {
  const providers = listLoginProviders();
  ctx.emit("login", { state: "form", providers });
  return { result: { providers } };
}

export async function loginSelectCommand(
  _ctx: StepCtx,
  rawArgs: unknown,
): Promise<{ result?: unknown }> {
  const args = asRecord(rawArgs);
  const provider = stringArg(args, "provider");
  if (findLoginProvider(provider) === null) {
    (_ctx).emit("login", { state: "error", provider, error: "unknown_provider" });
    return { result: { ok: false, error: "unknown_provider" } };
  }
  startDeviceLogin(provider);
  await settleAll();
  return { result: { ok: true, provider } };
}

export async function loginApiKeyCommand(
  ctx: StepCtx,
  rawArgs: unknown,
): Promise<{ result?: unknown }> {
  const args = asRecord(rawArgs);
  const provider = stringArg(args, "provider");
  const apiKey = stringArg(args, "apiKey");
  if (findLoginProvider(provider) === null || apiKey === "") {
    ctx.emit("login", { state: "error", provider, error: "invalid_credentials" });
    return { result: { ok: false, error: "invalid_credentials" } };
  }
  saveApiCredential(provider, apiKey);
  ctx.emit("login", { state: "success", provider });
  try {
    await refreshCatalogAndEmitModels();
  } catch {
    // 目录刷新失败不改变登录成功事实
  }
  if (provider === "opencode-go") {
    try {
      await refreshGoUsageAndEmit({
        providerId: provider,
        ...(typeof cfg().opencodeConsoleBase === "string" && cfg().opencodeConsoleBase !== ""
          ? { baseUrl: cfg().opencodeConsoleBase as string }
          : {}),
      });
    } catch {
      // 用量失败不改变登录成功事实
    }
  }
  return { result: { ok: true, provider } };
}

export async function loginCancelCommand(
  _ctx: StepCtx,
  _args: unknown,
): Promise<{ result?: unknown }> {
  const cancelled = cancelLogin();
  return { result: { cancelled } };
}

export async function catalogCommand(
  _ctx: StepCtx,
  _args: unknown,
): Promise<{ result?: unknown }> {
  try {
    const result = await refreshCatalogAndEmitModels();
    return { result: { ok: result.ok, items: result.items.length } };
  } catch {
    return { result: { ok: false } };
  }
}

export async function usageCommand(
  _ctx: StepCtx,
  rawArgs: unknown,
): Promise<{ result?: unknown }> {
  const args = asRecord(rawArgs);
  const provider = stringArg(args, "provider") || "opencode-go";
  try {
    const result = await refreshGoUsageAndEmit({
      providerId: provider,
      ...(typeof cfg().opencodeConsoleBase === "string" && cfg().opencodeConsoleBase !== ""
        ? { baseUrl: cfg().opencodeConsoleBase as string }
        : {}),
    });
    return { result };
  } catch {
    return { result: { ok: false, error: "usage_failed" } };
  }
}

export function currentAuthToken(providerId: string): string {
  return getCredential(providerId) ?? "";
}

export function selectedRouteState(sessionPath: string): string | null {
  const state = loadRouterState(sessionPath);
  return state?.model ?? null;
}
