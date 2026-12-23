// 流式 Markdown：稳定块/尾块切分、尾部节流控制器与 memo 渲染。
import { Box, Text } from "ink";
import { createElement, memo, useMemo, type ReactNode } from "react";
import {
  parseMarkdown,
  type MarkdownBlock,
} from "./parse.ts";
import { renderMarkdownBlock } from "./components.tsx";

/** 块签名：用于稳定块 memo/键，同内容同签名字节即可复用渲染结果。 */
export function stableBlockSignature(block: MarkdownBlock): string {
  return JSON.stringify(block);
}

export interface SplitMarkdownBlocks {
  stable: MarkdownBlock[];
  tail: MarkdownBlock[];
  /** 尾部是否为未闭合围栏。 */
  openFence: boolean;
}

/**
 * 把解析结果拆成「稳定块」（已提交/可 memo）与「尾块」（仍在变化，增量重渲染）。
 * 文本以换行结束且尾部不是未闭合围栏时，最后一块也视为稳定。
 */
export function splitStableBlocks(blocks: MarkdownBlock[], text: string): SplitMarkdownBlocks {
  if (blocks.length === 0) return { stable: [], tail: [], openFence: false };
  const last = blocks[blocks.length - 1];
  const openFence = last !== undefined && last.type === "code" && !last.closed;
  const endedBlock = /\n\s*$/.test(text);
  if (endedBlock && !openFence) {
    return { stable: blocks, tail: [], openFence: false };
  }
  return {
    stable: blocks.slice(0, -1),
    tail: last !== undefined ? [last] : [],
    openFence,
  };
}

export interface StreamMarkdownFrame {
  /** 上次实际解析的文本。 */
  parsedText: string;
  stable: MarkdownBlock[];
  tail: MarkdownBlock[];
  openFence: boolean;
  /** 上次解析时间（调用方提供，便于虚拟时钟测试）。 */
  parsedAt: number;
  /** 自上次解析以来是否收到新文本但被节流延迟。 */
  dirty: boolean;
}

export interface StreamMarkdownOptions {
  /** 尾部节流间隔，默认 50ms（≤20Hz 合帧；需求 ≤30 次/秒）。 */
  throttleMs?: number;
}

/**
 * 流式 Markdown 控制器：稳定块仅在其内容变化时触发新帧；尾块按 throttleMs 节流，
 * 提交/结束时可调用 flush 强制解析。纯函数式时间参数便于确定性测试。
 */
export class StreamMarkdownController {
  private readonly throttleMs: number;
  private pendingText = "";
  private hasParsed = false;
  private lastParseAt = 0;
  private frame: StreamMarkdownFrame = {
    parsedText: "",
    stable: [],
    tail: [],
    openFence: false,
    parsedAt: 0,
    dirty: false,
  };

  constructor(options: StreamMarkdownOptions = {}) {
    this.throttleMs = Math.max(0, options.throttleMs ?? 50);
  }

  get current(): StreamMarkdownFrame {
    return this.frame;
  }

  /** 每收到新文本调用；节流窗口内只记脏，不重解析。 */
  update(text: string, nowMs: number): StreamMarkdownFrame {
    this.pendingText = text;
    if (!this.hasParsed || nowMs - this.lastParseAt >= this.throttleMs) {
      return this.parse(text, nowMs);
    }
    if (this.frame.parsedText !== text) {
      this.frame = { ...this.frame, dirty: true };
    }
    return this.frame;
  }

  /** 强制解析（提交边界/流结束）；文本为空也返回空帧。 */
  flush(text?: string, nowMs = this.lastParseAt): StreamMarkdownFrame {
    const nextText = text !== undefined ? text : this.pendingText;
    return this.parse(nextText, nowMs);
  }

  private parse(text: string, nowMs: number): StreamMarkdownFrame {
    const blocks = parseMarkdown(text);
    const split = splitStableBlocks(blocks, text);
    this.hasParsed = true;
    this.lastParseAt = nowMs;
    this.pendingText = text;
    this.frame = {
      parsedText: text,
      stable: split.stable,
      tail: split.tail,
      openFence: split.openFence,
      parsedAt: nowMs,
      dirty: false,
    };
    return this.frame;
  }
}

interface MemoBlockProps {
  block: MarkdownBlock;
  blockKey: string;
  maxWidth?: number;
}

const MemoBlock = memo(
  function MemoBlock({ block, blockKey, maxWidth }: MemoBlockProps): ReactNode {
    return renderMarkdownBlock(block, blockKey, maxWidth);
  },
  (prev, next) =>
    prev.blockKey === next.blockKey &&
    prev.maxWidth === next.maxWidth &&
    stableBlockSignature(prev.block) === stableBlockSignature(next.block),
);

export interface MarkdownFullProps {
  /** 完整或流式中的 Markdown 文本。 */
  text: string;
  /** 测试可指定表格/总宽上限。 */
  maxWidth?: number;
}

/**
 * 完整 Markdown 视图：稳定块按签名 memo，尾块每次重渲染；未闭合围栏显示 streaming 标记。
 */
export function MarkdownFull({ text, maxWidth }: MarkdownFullProps): ReactNode {
  const blocks = useMemo(() => parseMarkdown(text), [text]);
  const split = useMemo(() => splitStableBlocks(blocks, text), [blocks, text]);
  const children: ReactNode[] = [];
  split.stable.forEach((block, index) => {
    const signature = stableBlockSignature(block);
    children.push(
      createElement(MemoBlock, {
        key: `s-${index}`,
        block,
        blockKey: `s-${index}-${signature.length}`,
        ...(maxWidth !== undefined ? { maxWidth } : {}),
      }),
    );
  });
  split.tail.forEach((block, index) => {
    const signature = stableBlockSignature(block);
    children.push(
      createElement(MemoBlock, {
        key: `t-${index}`,
        block,
        blockKey: `t-${index}-${signature.length}`,
        ...(maxWidth !== undefined ? { maxWidth } : {}),
      }),
    );
  });
  if (split.openFence) {
    children.push(
      createElement(Text, { key: "open-fence-hint", dimColor: true }, "(streaming)"),
    );
  }
  return createElement(Box, { flexDirection: "column" }, ...children);
}
