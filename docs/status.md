# 状态账本（防丢事项）

> 随引导消息滚动更新：已完成 / 进行中 / 待办。计划与决策以 `docs/plan.md` 为准。

## 已完成

- [x] 仓库初始化：README / AGENTS.md / docs/plan.md / .gitignore（main 直推、无 MR）
- [x] Q1–Q5 决议记录 + MIT LICENSE（D9–D13，见 plan §9）
- [x] 语义出处纪律（不逐行移植、克制提及参考项目、README 致意）
- [x] 取消 pi v3 适配器；改为自有导出（Markdown / JSONL）
- [x] C++ 规约与 skills 搬运并遵守：
  - `.agents/skills/modern-cpp/`
  - `AGENTS.instructions.md`（C++23 Minus 子集、BND-SYS/BND-FFI、FTXUI/TUI 约束）
  - `.clang-format` / `.clang-tidy`（路径适配）
  - `cmake/ThinkingStrictWarnings.cmake`（全量严格警告）
  - `script/check-cpp-boundaries.py`、`script/lint-cpp.sh`
- [x] hashline 文本文件读写套件移植：`src/runtime/textfile/`（hashline / snapshot_store / edit_patch / fs_ops / jsonl）+ `src/runtime/boundary/ffi.h` + `tests/hashline_test.cpp`（ctest 通过）
- [x] opencode 登录与认证后端移植（TS）：`extensions/providers/opencode/{console,auth_store,login,catalog,usage,registry,route_auth}.ts`、`extensions/providers/inflight.ts`、`extensions/router.ts`（路由态改为注入来源）、`extensions/effort.ts`、`extensions/providers/types.ts`
- [x] opencode TUI 前端交互状态机：`extensions/providers/opencode/login_ui.ts`（form/code/success/error/cancelled/expired + API Key 输入 + 验证码复制 + 安全链接白名单）
- [x] Bun 测试垫片与单测：`tests/support/engine/{runtime,net,crypto,granted}.ts`、`tests/opencode/*.test.ts`（12 测试，`bun test` 绿、`tsc --noEmit` 零错）
- [x] TUI 要求修订：**stream Markdown 必做**（标题/列表/表格/行内格式/围栏代码 ANSI 高亮/引用/链接；流式不整屏闪烁）；记录于 plan §6 与 AGENTS.instructions §3

## 进行中 / 下一步

- [ ] `thinking_tui`（FTXUI）壳与登录卡屏幕：消费 `LoginViewModel`、发出 `LoginCommand`（**待 S3 运行时/宿主通道就位**；目前 opencode 后端只在 Bun 垫片上可跑）
- [ ] FTXUI Stream Markdown 渲染器（独立模块 + 测试；TUI 目标建立后接入）
- [ ] 把 `engine:runtime / engine:net / engine:crypto / engine:granted` 移植为 C++ 运行时（QuickJS 绑定 + effect providers），替换 `tests/support/engine/*` 垫片
- [ ] 模型请求链路（wire/anthropic/openai 请求构造）与 opencode 路由 `resolveRouteApiKey` / `routeWireOptions` / 401 强刷重试接线（旧 thinking 行为待迁）
- [ ] S1 Durable Log & Fold → S2 Task Engine → S3 Runtime/View/CLI/TUI → S4 Extensions/Agent → S5 导出/收尾/v0.1

## 约定

- 每收到新的引导消息，先把新事项记入本账本，再继续当前工作；不因插话丢失在手任务。
- 阶段/子步骤粒度可以更细；每完成一块即提交 main 并勾销本账本。
