// 帮助覆盖层（? 或 /help 打开；Esc/? 关闭）。
import { Box, Text, useInput } from "ink";
import { commandHelpList } from "../commands.ts";

export interface HelpOverlayProps {
  isActive: boolean;
  onClose: () => void;
}

export function HelpOverlay({ isActive, onClose }: HelpOverlayProps) {
  useInput(
    (input, key) => {
      if (key.escape || input === "?" || input === "q") onClose();
    },
    { isActive },
  );
  const commands = commandHelpList();
  return (
    <Box flexDirection="column" borderStyle="round" borderColor="cyan" paddingX={1}>
      <Text bold color="cyan">帮助（Esc/? 关闭）</Text>
      <Text>输入：Enter 发送 · Shift+Enter 换行 · Ctrl+G steer · Ctrl+C 空输入退出/运行中 abort</Text>
      <Text>busy：Enter follow_up 排队 · Ctrl+G steer 引导 · Ctrl+C abort</Text>
      <Text>导航：Tab 检查面板 · ? 帮助 · Esc 关闭弹层/子代理 · Ctrl+L 清屏重绘 · PageUp/PageDown 历史</Text>
      <Text>审批：y/Enter 允许 · n/Esc 拒绝 · effect_uncertain：r 重试 / s 跳过</Text>
      <Text>登录卡：j/k 选择 · Enter 发起 · a API Key · c 复制(OSC 52) · o 打开链接 · r 重试 · Esc 取消</Text>
      <Text>模型面板：↑/↓ 选择 · Enter 切换 · 输入筛选 · Ctrl+R 刷新目录 · Esc 关闭</Text>
      {commands.map((spec) => (
        <Text key={spec.name}>
          {spec.usage} — {spec.summary}
        </Text>
      ))}
      <Text dimColor>按 Esc/? 关闭返回</Text>
    </Box>
  );
}
