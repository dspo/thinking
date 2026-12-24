// 模型选择面板：列出目录（event:models），支持输入筛选、上下选择、刷新与切换。
import { Box, Text, useInput } from "ink";
import { useEffect, useMemo, useRef, useState } from "react";
import {
  filterModels,
  modelContextShort,
  type ModelItem,
} from "../models.ts";

export interface ModelPickerProps {
  models: readonly ModelItem[];
  currentModel: string;
  pending: boolean;
  loaded: boolean;
  ok: boolean;
  error: string;
  initialFilter?: string;
  isActive: boolean;
  onSelect: (routeKey: string) => void;
  onRefresh: () => void;
  onClose: () => void;
  pageSize?: number;
}

function isCurrent(item: ModelItem, currentModel: string): boolean {
  return currentModel !== "" ? item.routeKey === currentModel : item.current;
}

function tagsOf(item: ModelItem): string {
  const tags: string[] = [];
  const context = modelContextShort(item.contextWindow);
  if (context !== "") tags.push(context);
  if (item.reasoning) tags.push("思考");
  if (item.free) tags.push("免费");
  if (!item.hasKey && !item.free) tags.push("无凭证");
  return tags.length > 0 ? ` · ${tags.join("/")}` : "";
}

export function ModelPicker({
  models,
  currentModel,
  pending,
  loaded,
  ok,
  error,
  initialFilter = "",
  isActive,
  onSelect,
  onRefresh,
  onClose,
  pageSize = 12,
}: ModelPickerProps) {
  const [filter, setFilter] = useState(initialFilter);
  const [selected, setSelected] = useState(() => {
    const initial = filterModels(models, initialFilter);
    if (initialFilter.trim() !== "") return 0;
    const index = initial.findIndex((item) => isCurrent(item, currentModel));
    return index >= 0 ? index : 0;
  });
  const hadModels = useRef(models.length > 0);

  const filtered = useMemo(() => filterModels(models, filter), [models, filter]);

  useEffect(() => {
    setSelected((current) => {
      if (filtered.length === 0) return 0;
      return Math.min(Math.max(0, current), filtered.length - 1);
    });
  }, [filtered.length]);

  // 首次拿到目录（或目录从空变为非空）时，默认定位到当前模型。
  useEffect(() => {
    if (!hadModels.current && models.length > 0 && filter.trim() === "") {
      const index = filtered.findIndex((item) => isCurrent(item, currentModel));
      if (index >= 0) setSelected(index);
    }
    hadModels.current = models.length > 0;
  }, [models.length, filtered, currentModel, filter]);

  useInput(
    (input, key) => {
      if (key.escape) {
        onClose();
        return;
      }
      if (key.ctrl && input === "r") {
        onRefresh();
        return;
      }
      if (key.return) {
        const chosen = filtered[selected];
        if (chosen !== undefined) onSelect(chosen.routeKey);
        return;
      }
      if (key.upArrow || (key.ctrl && input === "p")) {
        setSelected((current) => Math.max(0, current - 1));
        return;
      }
      if (key.downArrow || (key.ctrl && input === "n")) {
        setSelected((current) => Math.min(Math.max(0, filtered.length - 1), current + 1));
        return;
      }
      if (key.backspace || key.delete) {
        setFilter((current) => current.slice(0, -1));
        setSelected(0);
        return;
      }
      if (input !== "" && !key.ctrl && !key.meta) {
        setFilter((current) => `${current}${input}`);
        setSelected(0);
      }
    },
    { isActive },
  );

  const current = models.find((item) => isCurrent(item, currentModel));
  const total = filtered.length;
  const size = Math.max(1, pageSize);
  const start =
    total <= size ? 0 : Math.max(0, Math.min(selected - Math.floor(size / 2), total - size));
  const visible = filtered.slice(start, start + size);
  const end = start + visible.length;
  const currentText =
    currentModel !== ""
      ? current !== undefined
        ? `${current.name}（${current.routeKey}）`
        : currentModel
      : "未设置";

  return (
    <Box flexDirection="column" borderStyle="round" borderColor="cyan" paddingX={1}>
      <Text bold color="cyan">
        选择模型
        {loaded && ok ? ` · ${models.length} 个` : ""}
      </Text>
      <Text dimColor>当前：{currentText}</Text>
      <Text>
        筛选：{filter === "" ? "（直接输入名称 / provider / id）" : filter}
      </Text>
      {pending ? <Text color="yellow">正在刷新模型目录…</Text> : null}
      {!pending && loaded && !ok ? (
        <Text color="red">
          目录刷新失败：{error !== "" ? error : "unknown"}
          {models.length > 0 ? "（显示缓存模型）" : "（暂无模型）"} · Ctrl+R 重试
        </Text>
      ) : null}
      {!pending && !loaded ? <Text color="yellow">尚未加载模型目录…</Text> : null}
      {pending && models.length > 0 ? (
        <Text dimColor>已有目录可用，后台刷新中（Ctrl+R 重新拉取）</Text>
      ) : null}

      {visible.map((item, offset) => {
        const index = start + offset;
        const active = index === selected;
        const currentMark = isCurrent(item, currentModel) ? "● " : "  ";
        const dim = !active && !item.hasKey && !item.free;
        return (
          <Text key={item.routeKey} color={active ? "cyan" : undefined} dimColor={dim}>
            {active ? "› " : "  "}
            {currentMark}
            {item.name}
            <Text dimColor>
              {" · "}
              {item.routeKey}
              {tagsOf(item)}
            </Text>
          </Text>
        );
      })}

      {total === 0 ? (
        <Text dimColor>
          {models.length === 0
            ? pending || !loaded
              ? "暂无缓存模型，等待目录刷新…"
              : ok
                ? "目录为空：确认已 /login 登录 OpenCode 或按 Ctrl+R 刷新"
                : "暂无可用模型：检查网络/登录后按 Ctrl+R 重试"
            : `没有匹配「${filter}」的模型（Backspace 修改筛选）`}
        </Text>
      ) : null}

      {total > size ? (
        <Text dimColor>
          {start + 1}-{end} / {total}
        </Text>
      ) : null}
      <Text dimColor>
        ↑/↓ 选择 · Enter 切换 · 输入筛选 · Ctrl+R 刷新 · Esc 关闭
      </Text>
    </Box>
  );
}
