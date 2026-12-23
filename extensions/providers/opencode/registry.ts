// OpenCode provider 注册表：登录表单 providers 的来源（含 authed/email/orgName）。
// 两个 Thinking 源独占 provider：opencode-go（Go 订阅）与 opencode（Zen）。
// 后续 provider（BigModel 等）以同样条目加入（id/label/credentialKey）。
import { getAuthSummary } from "./auth_store.js";

export interface ProviderRegistration {
  /** 路由键前缀 / 命令中的 provider id。 */
  id: string;
  /** 登录表单展示名。 */
  label: string;
  /** auth.json 顶层凭证键（缺省同 id）。 */
  credentialKey?: string;
}

/** 登录表单 provider 条目（不含任何密钥材料）。 */
export interface LoginProviderInfo {
  id: string;
  label: string;
  authed: boolean;
  email?: string;
  orgName?: string;
}

/** 已注册 provider 清单（顺序即登录表单展示序）。 */
export const LOGIN_PROVIDERS: readonly ProviderRegistration[] = [
  { id: "opencode-go", label: "OpenCode Go" },
  { id: "opencode", label: "OpenCode Zen" },
];

export function findLoginProvider(id: string): ProviderRegistration | null {
  for (const provider of LOGIN_PROVIDERS) {
    if (provider.id === id) return provider;
  }
  return null;
}

/** 登录表单 providers 数组（读 auth_store 摘要；绝不含 key/token）。 */
export function listLoginProviders(): LoginProviderInfo[] {
  const out: LoginProviderInfo[] = [];
  for (const provider of LOGIN_PROVIDERS) {
    const summary = getAuthSummary(provider.credentialKey ?? provider.id);
    const info: LoginProviderInfo = {
      id: provider.id,
      label: provider.label,
      authed: summary.authed,
    };
    if (summary.email !== undefined) info.email = summary.email;
    if (summary.orgName !== undefined) info.orgName = summary.orgName;
    out.push(info);
  }
  return out;
}
