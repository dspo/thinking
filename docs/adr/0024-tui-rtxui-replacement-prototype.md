# ADR 0024：TUI 选型从 Bun + Ink 切换为 C++23 + RTXUI（原型先行）

- 状态：接受（2026-12-24 用户裁决）
- 背景：原 TUI 为 `tui/` 下 Bun + Ink（TS/React）应用，经 `bun:ffi` 加载 `libthinking_c`。用户要求删除当前 TUI 实现，改用 [RTXUI](https://github.com/ArthurSonzogni/RTXUI)（FTXUI 同作者的 C++23 终端 UI 库，MIT，HTML/CSS 模板 + 响应式绑定）重新实现生产级 TUI Agent；暂不要求 stream Markdown，按流式纯文本展示；正式接线前先交付可交互原型供用户过目，批准后再接功能；实施中允许修复 Thinking harness 缺陷但须符合 `docs/plan.md` 设计精神。同时要求处理 `git discuss` 的评审意见。
- 决策：
  1. **删除旧 TUI**：移除 `tui/`（TS/React/Ink 实现、Stream Markdown 组件、bun:ffi 客户端）与 `tests/tui/`，`package.json` 移除 `ink`/`react`/`marked`/`cli-highlight`/`@types/react`；Bun 仅保留作为扩展构建与 TS 测试工具。旧 ADR 0015 中 Bun+Ink 实现细节作为历史记录保留，其选型结论由本 ADR 取代。
  2. **新 TUI 形态**：`src/demo/` 为 C++23 + RTXUI 单进程应用 `thinking_tui`；RTXUI v0.1.5 经 CMake FetchContent 固定版本引入（仅 `THINKING_BUILD_TUI=ON` 时），链接 `rtxui::rtxui`，遵守仓库 C++23 Minus 规约与严格警告。接线后链接 `thinking_runtime`，通过 Host 命令/事件（`submit`/`poll` + `rtxui::PostTask`）消费视图协议，只有 UI 线程修改 RTXUI 状态。
  3. **原型先行**：先交付 `src/demo/` 可交互原型（mock 会话/流式/工具卡/审批/队列/登录/模型/会话列表/命令面板/检查/子代理/帮助 + 鼠标键盘交互，`--demo` 直达状态与 headless 文字截图），经用户批准后再接线真实功能；原型期不伪造写盘/宿主状态。原型交互测试 `tests/tui_prototype_test.cpp`（ctest `tui_prototype`）覆盖流式→审批、队列/steer、abort、弹层输入与焦点恢复、鼠标点击等。
  4. **UI 基线**：参考 opencode TUI 布局：顶部状态栏、可滚动转录（工具/思考折叠、审批卡、uncertain 卡、compaction）、流式纯文本区、队列、composer、右侧栏（会话信息/Todo/Tasks/子代理入口）、模态弹层（模型/会话/命令面板/帮助/检查/子代理/登录）；键位：Enter 发送、运行中 Enter follow_up / Ctrl+G steer、Esc 关闭/拒绝/中止、Ctrl+C abort/清空/退出、Ctrl+P 命令面板、Ctrl+O 会话、Ctrl+B 侧栏、Ctrl+X leader、F1 帮助、Tab slash 补全、PageUp/Down 滚动、↑/↓ 历史与选择。
  5. **Web 约束工作法**：原型按 RTXUI 组合式用法实现（模板只做绑定/条件/循环/事件，样式用 CSS；模板表达式不写运算；顶层 `<style>`；组件/元素状态通过绑定成员变化驱动 Render）。发现 RTXUI 的 DOM 路径恢复在 composer 前增删 `<if>` 节点时会干扰 textarea 双向绑定，采用稳定容器 + `.hidden{display:none}` 面板规避（记录于 `docs/spec/tui.md` §2/§3）。
  6. **单实例锁**：接线后启用 OS 建议锁（POSIX `flock` / Windows `LockFileEx`）替代旧 Bun 版本的 stale-lock `unlinkSync`，消除 TOCTOU（对应评审线程 th_NFS17E）。
- 影响：TUI 栈与构建目标变更；核心库零 UI 依赖不变；C ABI 保留供其它嵌入方使用；C++ TUI 原型期不改变运行时/内核行为。`docs/plan.md` D8/§6、`docs/spec/tui.md`、`docs/architecture.md`、`README.md`、`NOTICE` 同步更新。

## 后续（同日）

- 用户批准原型后已完成正式接线：`thinking_tui` 默认链接 `thinking_runtime`，`TuiBackend` 持有 `thinking::Host` 与 OS 建议锁；UI 线程经 `PostDelayedTask` 轮询 `Host::poll`，慢 `invoke` 走工作线程，`cancelActiveInvoke` 经 Host abort-cancel 取消；runtime 增加 invoke `ctx.emit` 即时事件钩子以支持登录 code 在设备流等待期间实时显示。新增 `tests/tui_host_test.cpp`（ctest `tui_host`），`--demo` 仅保留 UI 冒烟快照；详见 `docs/spec/tui.md`。
