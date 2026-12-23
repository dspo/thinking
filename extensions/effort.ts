// reasoning effort 档位（UI 推理力度选择器 ↔ 业务单一真源）。
//
// 键集即档位梯（UI 菜单按此枚举，dispatch set_effort 按此校验，agent buildBody
// 按此取 thinking budget）：off = 不开 extended thinking（budget 0 → 不注入
// thinking 字段）；其余为 Anthropic budget_tokens。max 取 24000：maxTokens =
// budget + 4096（agent.ts buildBody）须落在 32k 输出帽的模型（opus 系）之内，
// 不顶 63999 的厂商上限。缺省档 off（cfg.reasoningEffort 未设 = 无 thinking，
// 与既有行为逐位一致）。
export const EFFORT_LEVELS = ["off", "low", "medium", "high", "max"] as const;

export type EffortLevel = (typeof EFFORT_LEVELS)[number];

export const EFFORT_BUDGET: Record<EffortLevel, number> = {
  off: 0,
  low: 2048,
  medium: 8192,
  high: 16384,
  max: 24000,
};

/** 档位校验（dispatch set_effort 的严格面；非字符串/非法值一律 false，不归一）。 */
export function isEffortLevel(value: unknown): value is EffortLevel {
  return typeof value === "string" && (EFFORT_LEVELS as readonly string[]).includes(value);
}

/** cfg.reasoningEffort → thinking budget；off/未设/非法 → undefined（不注入 thinking）。 */
export function effortBudgetOf(raw: string | undefined): number | undefined {
  if (!isEffortLevel(raw)) return undefined;
  const budget = EFFORT_BUDGET[raw];
  return budget > 0 ? budget : undefined;
}

/**
 * cfg.reasoningEffort → OpenAI reasoning_effort（Chat：reasoning_effort；Responses：
 * reasoning.effort + summary:"auto"）；off/未设/非法 → undefined；max → high（OpenAI 档位
 * 最高为 high，不臆造 xhigh）。
 */
export function effortReasoningOf(raw: string | undefined): "low" | "medium" | "high" | undefined {
  if (!isEffortLevel(raw)) return undefined;
  if (raw === "low" || raw === "medium" || raw === "high") return raw;
  if (raw === "max") return "high";
  return undefined;
}
