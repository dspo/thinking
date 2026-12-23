# ADR 0007：九段提示词装配快照、同步项目发现与工具 delta

- 状态：接受（T4.6）
- 背景：extensions.md §3 要求每 run 一次提示词快照、九段顺序/空段省略、project_context 与 skills 注入、compaction 后重注入，以及工具增删只追加 delta 块；同时要保证同输入装配逐字节一致与 recipe/prompt doc hash 一致。
- 决策：
  1. `instructions` 扩展提供冻结九段原文常量/纯函数（`sections.ts`）与 AGENTS*.md 发现/32KiB UTF-8 截断/重注入格式（`project_context.ts`）；注册 `project_context` section（order 50）。
  2. `skills` 扩展发现 `<cwd>/.agents/skills/*/SKILL.md` 与 `~/.config/thinking/skills/*/SKILL.md`，解析 front-matter，按 name 排序，上限 32 个/128KiB，注册 `skills` section（order 60）。
  3. 为避免提示词装配阶段经 effect journal 写盘改变 outcome 提交 seq（破坏扩展对 recipe/task 确定性 id 的推导），Host `StepCtx` 增加只读同步发现辅助 `readTextFile(path)` / `listDir(path)` 与 `renderRegistrySections()` / `registryTools()`；section render 接收 `{session, ctx?}` 并同步产出文本。读取项目文件不经过 effect journal，但每 run 结果快照进 `live.promptState`。
  4. `generation/src/prompt_build.ts` 按 `preamble→tools→harness→environment→registry sections(project_context, skills)→discipline→finishing→context-management→addendum` 装配，空段省略；section/tool hash 用 `ctx.hash64`；`systemText`/sections/tools 存入 `live.promptState` 每 run 固定。工具 hash/请求体用递归键排序的 `stableJson`，保证内存态与日志重读后逐字节一致。
  5. `tool_delta.ts`：首请求固定 `initialTools` 数组；后续 prepare 比较 `knownTools` 与当前 registry tools，只追加 `tool_addition` / `tool_removal` 块到 `toolDeltas`，请求体在消息尾部追加这些块且顶层 tools 不变。
  6. prompt doc 记录 `{recipeId, sections:[{name,origin,hash}], tools:[{name,origin,hash}], missing}`；recipe 的 sections/tools hash 与之一致；`promptState.tools` 保持初始快照。
  7. compaction 成功后首个 prepare 检测新 compaction entry，用 project files 生成 `<harness type="project_instructions">…</harness>` 存入 `promptState.pendingReinject`，下一个 request body 尾部作为 meta-user 加入并清空，后续请求不再注入。
  8. Host 向 ctx.session 注入 `host:{platform,shell,home}`（HostOptions.platform/shell 可覆盖，缺省 OS/SHELL env）供 environment 段使用。
- 影响：仅扩展提示词内容/私有 live 状态与只读发现辅助；核心 entry/doc/recipe schema 不变。
