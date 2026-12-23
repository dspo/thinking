# ADR 0010：Recipe 渲染分层（render + Anthropic/OpenAI 两族 wire）

- 状态：接受（T4.9）
- 背景：extensions.md §3/T4.9 要求按方言渲染 system sections/tools/messages/cache_control 断点与 OpenAI 两 wire，并满足 I4（request bytes 由日志 recipe/projection 确定性重算，bodyHash 一致）。
- 决策：
  1. `extensions/generation/src/render.ts`：`projectEntriesToMessages` 从投影 entries 生成规范消息（user/assistant text/thinking/tool_use/provider_state、tool_result 分组、custom thinking.reminder→user、toolDeltas 尾块、compaction 重注入保险丝 `reinject` 尾 user）；`renderWireBody(input)` 按 `wire` 分发并使用 `stableJson`（递归键排序）保证内存态/重读日志逐字节一致。
  2. `wire_anthropic.ts`：Anthropic Messages 形状（system 数组/cache_control、tools input_schema 与 tools-last 断点、messages、max_tokens/stream），默认 cacheBreakpoints `["system-end","tools-last","last-user-end"]` 在 system 末块/末工具/末 user 文本加 `{type:"ephemeral"}`。
  3. `wire_openai.ts`：`openai-completions`（system message、tools function、assistant tool_calls/reasoning_content、tool role、stream_options include_usage、reasoning_effort effort 映射 off 省略/max→high）与 `openai-responses`（instructions、input items input_text/output_text/function_call/function_call_output、provider_state items 回放、max_output_tokens、reasoning {effort,summary:"auto"}、function tools）。
  4. generation `writeRecipe`/`request` 共用 `renderBody` → `renderWireBody`；recipe.bodyHash = `ctx.hash64(body)`；request 前校验最新 recipe bodyHash 与重新渲染 bodyHash 一致，不符 `recipe_bytes_mismatch` 不发送；retry/steering/compaction/重注入均以新 recipe 或同 recipe 字节一致方式记录/发送。
- 影响：仅扩展侧渲染模块与请求体形状；recipe/generated op schema 不变。
