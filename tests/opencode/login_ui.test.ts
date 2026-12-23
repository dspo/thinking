// TUI 登录前端交互状态机（login_ui）测试：状态折叠、命令翻译、验证链接白名单、复制回执。
import { expect, test } from "bun:test";
import {
  LoginViewModel,
  isSafeLoginUri,
} from "../../extensions/providers/opencode/login_ui.ts";

const PROVIDERS = [
  { id: "opencode-go", label: "OpenCode Go", authed: false },
  { id: "opencode", label: "OpenCode Zen", authed: true, email: "z@example.com", orgName: "Zen Org" },
];

test("login_ui: form → code → success 状态折叠与命令翻译", () => {
  const vm = new LoginViewModel();
  expect(vm.state.kind).toBe("hidden");
  expect(vm.openForm()).toEqual({ cmd: "login" });

  vm.handleEvent({ state: "form", providers: PROVIDERS });
  expect(vm.state.kind).toBe("form");
  expect(vm.state.providers).toHaveLength(2);
  expect(vm.providerStatusText(PROVIDERS[0])).toBe("未登录");
  expect(vm.providerStatusText(PROVIDERS[1])).toBe("已登录（z@example.com @ Zen Org）");
  expect(vm.selectProvider("opencode-go")).toEqual({ cmd: "login_select", provider: "opencode-go" });

  // API Key 输入区：空 key 不发送；提交带 provider；状态切换时复位。
  vm.openApiKey("opencode");
  expect(vm.apiKeyTarget()).toBe("opencode");
  expect(vm.submitApiKey("   ")).toBeNull();
  expect(vm.submitApiKey(" zen-key ")).toEqual({
    cmd: "login_api_key",
    provider: "opencode",
    apiKey: "zen-key",
  });

  vm.handleEvent({
    state: "code",
    provider: "opencode-go",
    userCode: "ABCD-1234",
    verificationUri: "https://opencode.ai/device?code=ABCD-1234",
    expiresAt: 1234567890,
  });
  expect(vm.state.kind).toBe("code");
  expect(vm.state.apiKeyProvider).toBe("");
  expect(vm.state.userCode).toBe("ABCD-1234");
  expect(vm.providerLabel()).toBe("OpenCode Go");
  expect(isSafeLoginUri(vm.state.verificationUri)).toBe(true);
  expect(vm.copyCode()).toBe("ABCD-1234");
  expect(vm.state.copied).toBe(true);
  vm.clearCopied();
  expect(vm.state.copied).toBe(false);
  expect(vm.cancel()).toEqual({ cmd: "login_cancel" });

  vm.handleEvent({
    state: "success",
    provider: "opencode-go",
    email: "dev@example.com",
    orgName: "Alpha",
  });
  expect(vm.state.kind).toBe("success");
  expect(vm.accountLine()).toBe("dev@example.com @ Alpha");

  vm.handleEvent({ state: "error", provider: "opencode-go", error: "expired_token" });
  expect(vm.state.kind).toBe("error");
  expect(vm.state.error).toBe("expired_token");
  expect(vm.retryProvider()).toBe("opencode-go");

  vm.handleEvent({ state: "cancelled", provider: "opencode-go" });
  expect(vm.state.kind).toBe("cancelled");

  vm.handleEvent({ state: "expired", provider: "opencode-go" });
  expect(vm.state.kind).toBe("expired");

  vm.reset();
  expect(vm.state.kind).toBe("hidden");
});

test("login_ui: 验证链接白名单只放行 https 的受信主机", () => {
  expect(isSafeLoginUri("https://opencode.ai/device?code=X")).toBe(true);
  expect(isSafeLoginUri("https://console.opencode.ai/device")).toBe(true);
  expect(isSafeLoginUri("https://localhost:3000/cb")).toBe(true);
  expect(isSafeLoginUri("https://127.0.0.1/cb")).toBe(true);
  expect(isSafeLoginUri("http://opencode.ai/device")).toBe(false);
  expect(isSafeLoginUri("https://evil.example/device")).toBe(false);
  expect(isSafeLoginUri("https://opencode.ai.evil.example/")).toBe(false);
  expect(isSafeLoginUri("")).toBe(false);
});
