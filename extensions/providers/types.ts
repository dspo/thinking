// 共享模型类型（从 Qink thinking.js 业务层裁剪搬运）。
export interface PickerModel {
  provider: string;
  id: string;
  name: string;
  providerName?: string;
  contextWindow: number;
  reasoning: boolean;
  hasKey: boolean;
  input?: string[];
  current: boolean;
}

export type CacheRetention = "short" | "long" | "none";
