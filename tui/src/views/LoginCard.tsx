// 登录卡：投影 LoginViewModel 状态（form/code/success/error/cancelled/expired）与键位。
import { Box, Text, useInput } from "ink";
import { useEffect, useMemo, useState } from "react";
import {
  LoginViewModel,
  type LoginCommand,
  type LoginViewState,
} from "../../../extensions/providers/opencode/login_ui.ts";
import { osc52Copy, osc8Link } from "../osc.ts";

export interface LoginCardProps {
  login: LoginViewState;
  isActive: boolean;
  onCommand: (command: LoginCommand) => void;
  onClose?: () => void;
  onOpenUri?: (uri: string) => void;
  /** 测试注入：接收 OSC 序列（默认写 stdout）。 */
  onOsc?: (sequence: string) => void;
}

export function LoginCard({
  login,
  isActive,
  onCommand,
  onClose,
  onOpenUri,
  onOsc,
}: LoginCardProps) {
  const [view, setView] = useState<LoginViewState>(() => ({
    ...login,
    providers: [...login.providers],
  }));
  const [selected, setSelected] = useState(0);
  const [apiKeyInput, setApiKeyInput] = useState("");
  const [copied, setCopied] = useState(false);

  useEffect(() => {
    setView({ ...login, providers: [...login.providers] });
    setApiKeyInput("");
    setCopied(false);
  }, [login]);

  const model = useMemo(() => new LoginViewModel(view), [view]);
  const providers = view.providers;
  const selectedIndex = providers.length === 0 ? 0 : Math.min(selected, providers.length - 1);
  const selectedProvider = providers[selectedIndex];
  const apiKeyOpen = view.apiKeyProvider !== "";

  const emitOsc = (sequence: string) => {
    if (onOsc !== undefined) {
      onOsc(sequence);
      return;
    }
    try {
      process.stdout.write(sequence);
    } catch {
      // 无 TTY 时忽略剪贴板序列
    }
  };

  const copyCode = () => {
    const vm = new LoginViewModel(view);
    const code = vm.copyCode();
    if (code === null) return;
    setView(vm.state);
    setCopied(true);
    emitOsc(osc52Copy(code));
  };

  useInput(
    (input, key) => {
      if (view.kind === "hidden") return;
      if (view.kind === "form") {
        if (apiKeyOpen) {
          if (key.escape) {
            const vm = new LoginViewModel(view);
            vm.closeApiKey();
            setView(vm.state);
            setApiKeyInput("");
            return;
          }
          if (key.return) {
            const vm = new LoginViewModel(view);
            vm.openApiKey(view.apiKeyProvider);
            const command = vm.submitApiKey(apiKeyInput);
            setView(vm.state);
            if (command !== null) {
              onCommand(command);
              setApiKeyInput("");
            }
            return;
          }
          if (key.backspace || key.delete) {
            setApiKeyInput((current) => current.slice(0, -1));
            return;
          }
          if (input !== "" && !key.ctrl && !key.meta) {
            setApiKeyInput((current) => `${current}${input}`);
          }
          return;
        }
        if (key.upArrow || input === "k") {
          setSelected((current) => Math.max(0, current - 1));
        } else if (key.downArrow || input === "j") {
          setSelected((current) =>
            Math.min(Math.max(0, providers.length - 1), current + 1),
          );
        } else if (key.return) {
          if (selectedProvider !== undefined) {
            onCommand(model.selectProvider(selectedProvider.id));
          }
        } else if (input === "a") {
          const providerId = selectedProvider?.id ?? "";
          if (providerId !== "") {
            const vm = new LoginViewModel(view);
            vm.openApiKey(providerId);
            setView(vm.state);
            setApiKeyInput("");
          }
        } else if (input === "r") {
          onCommand(model.openForm());
        } else if (key.escape) {
          onClose?.();
        }
        return;
      }
      if (view.kind === "code") {
        if (input === "c") {
          copyCode();
        } else if (input === "o") {
          if (view.verificationUri !== "") {
            if (onOpenUri !== undefined) onOpenUri(view.verificationUri);
            else emitOsc(osc8Link(view.verificationUri, view.verificationUri));
          }
        } else if (key.escape) {
          onCommand(model.cancel());
        }
        return;
      }
      if (view.kind === "success") {
        if (input !== "" || key.return || key.escape) onClose?.();
        return;
      }
      if (view.kind === "error" || view.kind === "cancelled" || view.kind === "expired") {
        if (input === "r") {
          const provider = model.retryProvider();
          if (provider !== "") onCommand(model.selectProvider(provider));
          else onCommand(model.openForm());
        } else if (key.escape || key.return) {
          if (view.kind === "error" || view.kind === "expired") {
            const provider = model.retryProvider();
            if (key.escape) {
              onClose?.();
              return;
            }
            if (provider !== "") onCommand(model.selectProvider(provider));
            else onClose?.();
          } else {
            onClose?.();
          }
        }
      }
    },
    { isActive },
  );

  if (view.kind === "hidden") return null;

  const title = "OpenCode 登录";
  if (view.kind === "form") {
    return (
      <Box flexDirection="column" borderStyle="round" borderColor="cyan" paddingX={1}>
        <Text bold color="cyan">{title}</Text>
        {providers.length === 0 ? <Text dimColor>（无可用 provider，按 r 刷新）</Text> : null}
        {providers.map((provider, index) => (
          <Box key={provider.id}>
            <Text color={index === selectedIndex ? "cyan" : undefined}>
              {index === selectedIndex ? "› " : "  "}
              {provider.label}（{provider.id}） · {model.providerStatusText(provider)}
            </Text>
          </Box>
        ))}
        {apiKeyOpen ? (
          <Box>
            <Text color="yellow">API Key（{view.apiKeyProvider}）：</Text>
            <Text>{apiKeyInput === "" ? "输入…" : "•".repeat(Math.min(apiKeyInput.length, 24))}</Text>
            <Text dimColor> · Enter 提交 · Esc 收起</Text>
          </Box>
        ) : null}
        <Text dimColor>
          j/k 选择 · Enter 发起登录 · a API Key · r 刷新 · Esc 关闭
        </Text>
      </Box>
    );
  }
  if (view.kind === "code") {
    const safe = /^https:\/\//i.test(view.verificationUri);
    const link = safe ? osc8Link(view.verificationUri, view.verificationUri) : view.verificationUri;
    return (
      <Box flexDirection="column" borderStyle="round" borderColor="yellow" paddingX={1}>
        <Text bold color="yellow">
          {title} · {model.providerLabel()}
        </Text>
        <Text color="cyan" bold>
          {view.userCode}
        </Text>
        <Text>{link}</Text>
        <Text dimColor>
          o 打开链接 · c 复制验证码（OSC 52） · Esc 取消{copied ? " · 已复制验证码" : ""}
        </Text>
      </Box>
    );
  }
  if (view.kind === "success") {
    const account = model.accountLine();
    return (
      <Box flexDirection="column" borderStyle="round" borderColor="green" paddingX={1}>
        <Text bold color="green">
          {title} · 已登录 {model.providerLabel()}
        </Text>
        {account !== "" ? <Text>{account}</Text> : null}
        <Text dimColor>任意键关闭</Text>
      </Box>
    );
  }
  if (view.kind === "error") {
    return (
      <Box flexDirection="column" borderStyle="round" borderColor="red" paddingX={1}>
        <Text bold color="red">
          {title} · 登录失败
        </Text>
        <Text>{view.error}</Text>
        <Text dimColor>r 重试 · Esc 关闭</Text>
      </Box>
    );
  }
  if (view.kind === "cancelled") {
    return (
      <Box flexDirection="column" borderStyle="round" borderColor="gray" paddingX={1}>
        <Text bold>{title} · 已取消</Text>
        <Text dimColor>r 重新登录 · Esc 关闭</Text>
      </Box>
    );
  }
  return (
    <Box flexDirection="column" borderStyle="round" borderColor="red" paddingX={1}>
      <Text bold color="red">
        {title} · 登录已过期
      </Text>
      <Text dimColor>r 重新登录 · Esc 关闭</Text>
    </Box>
  );
}
