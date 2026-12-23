// OpenCode 登录前端交互状态机（TUI 视图层用；语义搬运自 Qink thinking.js 的 LoginCard）。
//
// 只做两件事：
//   1. 把后端 emit("login", …) 事件折叠成视图状态（form / code / success / error / cancelled / expired）；
//   2. 把用户动作翻译成宿主命令（login / login_select / login_api_key / login_cancel）。
// 不触网、不碰凭证、不渲染：TUI 投影本状态到 FTXUI 屏幕即可。
import type { LoginProviderInfo } from "./registry.js";

export type LoginStateKind =
  | "hidden"
  | "form"
  | "code"
  | "success"
  | "error"
  | "cancelled"
  | "expired";

/** 后端 emit("login", payload) 的形状。 */
export interface LoginBackendEvent {
  state: Exclude<LoginStateKind, "hidden">;
  providers?: LoginProviderInfo[];
  provider?: string;
  userCode?: string;
  verificationUri?: string;
  expiresAt?: number;
  email?: string;
  orgName?: string;
  error?: string;
}

/** 宿主命令（与旧 dispatch 协议同名，可直接映射到新内核命令提交）。 */
export type LoginCommand =
  | { cmd: "login" }
  | { cmd: "login_select"; provider: string }
  | { cmd: "login_api_key"; provider: string; apiKey: string }
  | { cmd: "login_cancel" };

export interface LoginViewState {
  kind: LoginStateKind;
  providers: LoginProviderInfo[];
  provider: string;
  userCode: string;
  verificationUri: string;
  expiresAt: number;
  email: string;
  orgName: string;
  error: string;
  /** form 态：当前展开 API Key 输入的 provider（"" = 未展开）。 */
  apiKeyProvider: string;
  /** 验证码复制回执短态（由视图层在 1.5s 后调用 clearCopied）。 */
  copied: boolean;
}

const SAFE_URI_HOSTS = new Set([
  "console.opencode.ai",
  "opencode.ai",
  "localhost",
  "127.0.0.1",
]);

/** 只放行 https 且主机在白名单内的验证链接（防钓鱼/非安全跳转）。 */
export function isSafeLoginUri(url: string): boolean {
  const text = String(url ?? "");
  if (!/^https:\/\//i.test(text)) return false;
  const host = text.replace(/^https:\/\//i, "").split(/[/?#:]/)[0].toLowerCase();
  return SAFE_URI_HOSTS.has(host);
}

export function emptyState(): LoginViewState {
  return {
    kind: "hidden",
    providers: [],
    provider: "",
    userCode: "",
    verificationUri: "",
    expiresAt: 0,
    email: "",
    orgName: "",
    error: "",
    apiKeyProvider: "",
    copied: false,
  };
}

/**
 * 纯归约：把一条 login 事件折叠进既有视图状态（`LoginViewModel.handleEvent` 的内核，
 * 便于 store 纯函数与 React 状态共享同一语义）。
 */
export function applyLoginEvent(
  currentState: LoginViewState,
  event: LoginBackendEvent,
): LoginViewState {
  const prevKind = currentState.kind;
  const next: LoginViewState = {
    ...emptyState(),
    kind: event.state,
    providers: [...currentState.providers],
  };
  switch (event.state) {
    case "form":
      next.providers = event.providers !== undefined ? [...event.providers] : [];
      break;
    case "code":
      next.provider = event.provider ?? "";
      next.userCode = event.userCode ?? "";
      next.verificationUri = event.verificationUri ?? "";
      next.expiresAt = event.expiresAt ?? 0;
      break;
    case "success":
      next.provider = event.provider ?? "";
      next.email = event.email ?? "";
      next.orgName = event.orgName ?? "";
      break;
    case "error":
      next.provider = event.provider ?? "";
      next.error = event.error ?? "";
      break;
    case "cancelled":
    case "expired":
      next.provider = event.provider ?? "";
      break;
  }
  if (prevKind !== event.state) next.apiKeyProvider = "";
  return next;
}

export class LoginViewModel {
  private current: LoginViewState = emptyState();

  constructor(initial?: LoginViewState) {
    if (initial !== undefined) {
      this.current = { ...initial, providers: [...initial.providers] };
    }
  }

  /** 当前视图状态（只读快照；调用方不得原地修改）。 */
  get state(): LoginViewState {
    return { ...this.current, providers: [...this.current.providers] };
  }

  /** 折叠一条后端 login 事件。状态切换时重置 API Key 展开态（对应 QML onLoginStateChanged）。 */
  handleEvent(event: LoginBackendEvent): void {
    this.current = applyLoginEvent(this.current, event);
  }

  /** 请求登录表单（`login` 命令）。 */
  openForm(): LoginCommand {
    return { cmd: "login" };
  }

  /** 点击 provider 行 → 发起 device flow。 */
  selectProvider(provider: string): LoginCommand {
    return { cmd: "login_select", provider };
  }

  /** 展开某 provider 的 API Key 输入区。 */
  openApiKey(provider: string): void {
    this.current.apiKeyProvider = provider;
  }

  closeApiKey(): void {
    this.current.apiKeyProvider = "";
  }

  /** 提交 API Key（空 key 不发送，返回 null）。 */
  submitApiKey(key: string): LoginCommand | null {
    const trimmed = key.trim();
    const provider = this.current.apiKeyProvider;
    if (provider === "" || trimmed === "") return null;
    return { cmd: "login_api_key", provider, apiKey: trimmed };
  }

  /** 取消登录（form / code / error 态均可）。 */
  cancel(): LoginCommand {
    return { cmd: "login_cancel" };
  }

  /** 取当前验证码（无验证码时 null），并置复制回执。 */
  copyCode(): string | null {
    const code = this.current.userCode;
    if (code === "") return null;
    this.current.copied = true;
    return code;
  }

  clearCopied(): void {
    this.current.copied = false;
  }

  /** 当前展开 API Key 的目标 provider（缺省回落第一个 provider / opencode-go）。 */
  apiKeyTarget(): string {
    if (this.current.apiKeyProvider !== "") return this.current.apiKeyProvider;
    const first = this.current.providers[0];
    return first !== undefined ? first.id : "opencode-go";
  }

  providerLabel(provider = this.current.provider): string {
    for (const p of this.current.providers) {
      if (p.id === provider) return p.label;
    }
    return provider !== "" ? provider : "Provider";
  }

  providerStatusText(p: LoginProviderInfo): string {
    if (p.authed !== true) return "未登录";
    const detail = [p.email ?? "", p.orgName ?? ""].filter((s) => s !== "");
    return detail.length > 0 ? `已登录（${detail.join(" @ ")}）` : "已登录";
  }

  accountLine(): string {
    const parts: string[] = [];
    if (this.current.email !== "") parts.push(this.current.email);
    if (this.current.orgName !== "") parts.push(this.current.orgName);
    return parts.join(" @ ");
  }

  /** 重试目标 provider（error/expired/cancelled 态重发 device flow）。 */
  retryProvider(): string {
    if (this.current.provider !== "") return this.current.provider;
    const first = this.current.providers[0];
    return first !== undefined ? first.id : "";
  }

  /** 重置回初始态（视图关闭时）。 */
  reset(): void {
    this.current = emptyState();
  }
}
