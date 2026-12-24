# Thinking TUI（C++23 + RTXUI）与 `--demo` 快照复核

> 定位：`src/demo/` 是随仓参考/演示 TUI（非本仓生产级交付物）。
> 状态：**原型已获用户批准并完成正式接线**（ADR 0024）。`thinking_tui` 默认连接真实 `thinking::Host` / 视图协议（sessions-root 单实例锁、真实扩展与流式事件）；本页快照由 `--demo` mock 状态生成，仅用于 UI 复核与回归，不读写真实会话。

## 如何体验

```sh
# 构建（RTXUI v0.1.5 经 FetchContent 在首次配置时拉取）
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target thinking_tui -j 8

# 正式模式（默认）：连接真实 Host（推荐终端 ≥ 108x34；窄于 96 列侧栏自动隐藏）
./build/thinking_tui --sessions-root "$SESSIONS" --cwd "$PWD"
./build/thinking_tui --sessions-root "$SESSIONS" --cwd "$PWD" --model opencode-go/glm-5.2 --provider opencode-go
#   默认恢复最近活跃会话；--new 强制新建，--session ID 打开指定会话；也可在 TUI 中 /new /sessions /fork /rename 管理多个会话。
#   可在 TUI 中 /login 登录、/model /effort /access /approval、/new /sessions /fork /rename /export /inspect /help；发送消息即真实生成/流式/工具/审批。

# 原型快照（mock 数据，不读取/写真实会话）
./build/thinking_tui --demo chat
./build/thinking_tui --demo approval
RTXUI_STRICT=1 RTXUI_HEADLESS=100x32 ./build/thinking_tui --demo chat < /dev/null   # headless 文字快照冒烟
```

## 交互清单（可在原型中实际按键/点击体验）

- **会话/流式**：在 composer 输入并 `Enter` 发送 → 状态栏 `running`（脉动）、可见流式草稿带 thinking 行与 `▍` 光标、纯文本逐段追加（真实模式来自 `live.patch`，无 user/assistant 文字标签；assistant 无左侧竖线）；完成提交为 assistant 条目；工具请求在 ask 模式下触发审批卡；`y/Enter` 允许、`n/Esc` 拒绝（真实模式由 `approval` 命令驱动，`--demo` 用脚本化回复）。
- **队列/steer**：运行中 `Enter` 入队 `follow_up`，`Ctrl+G` 入队 `steer`；当前轮结束按 FIFO 投递为新的 user 行并继续模拟一轮；`Esc` 或 `Ctrl+C` 中止流式并显示 `runFailure=aborted`。
- **斜杠命令/补全**：输入 `/` 出现候选面板；`Tab` 补全；`/model`（打开模型弹层并筛选/切换）、`/effort`、`/access`、`/approval`、`/compact`、`/rename`、`/fork`、`/export`、`/login`、`/new`、`/sessions`、`/inspect`、`/help`、`/sidebar`、`/quit`；非法参数 toast 提示。
- **命令面板/会话/模型**：`Ctrl+P` 命令面板（筛选 + Enter 执行）；`Ctrl+O` 会话列表（筛选/打开/新建）；`Ctrl+X m` 或点击顶栏模型 pill 打开模型选择；`Ctrl+B` 开关侧栏。
- **登录卡**：`/login` 打开表单 → `j/k` 选择 provider、`a` 展开 API Key 输入（密码掩码）、`Enter` 发起设备码流程 → 真实模式由 `event:login` 显示验证码（`login_select` 等待期间即时可见）、`c` 复制验证码（OSC 52）/`o` 打开链接、`Esc` 取消在飞流程并关闭；`--demo` 下 `Enter` 模拟授权成功。成功关闭后自动恢复 composer 焦点。
- **检查/子代理/帮助**：`Ctrl+X i` 或 `/inspect` 打开 4 标签面板（1-4 切换）；侧栏「查看子代理会话（只读）」打开只读转录；`F1` 或 `/help` 打开帮助；`Esc` 关闭。
- **鼠标**：点击工具卡/thinking 展开折叠（显示编号行/Edit diff 等）；点击 Todo 切换 done/active/pending；点击侧栏链接/弹层行/按钮；滚轮/滚动条滚动转录。
- **列表与设置**：`PageUp/PageDown` 滚动转录；composer 为空时 `↑/↓` 翻阅历史；弹层内 `↑/↓` 选择。

## 原型画面（`RTXUI_HEADLESS=100x32 RTXUI_STRICT=1` 文字快照）

### `chat` — 默认会话：顶部状态栏、可滚动转录（user/assistant/thinking/工具卡）、侧栏 Todo/Tasks、composer 与底部提示

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃  Add retry handling to the fetch client and update the        │  Add retry handling to fetch
  ┃  tests.                                                       │  client
                                                                  │  ~/projects/demo/fetch-client
    I'll start by reviewing the fetch client and its test         │
    suite.                                                        │  会话
                                                                  │  model      opencode-go/glm-5.2
  ┃ thinking 1.4s ▸                                               │  effort     high
                                                                  │  status      idle
  ┃ ⚙ Read src/api/client.ts · 182 lines ▸                        │  context    42.3k / 128k
                                                                  │  cache      86%
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │
                                                                  │  Todo
    I found two gaps: no timeout handling and tests assume        │  ☑ Inspect fetch client and
    fetch is called once. I'll add a bounded retry helper with    │    tests
    exponential backoff and jitter for idempotent requests,       │  ◐ Add bounded retry policy
    then extend the tests to cover 429/503 responses.             │  ☐ Cover 429/503 retries with
                                                                  │    tests
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │  ☐ Run npm test and lint
                                                                  │
    Implemented `fetchWithRetry` with up to 4 attempts,           │  Tasks
    250ms→2s exponential backoff and jitter; only idempotent      │  generation@0.1.0          done
    methods retry. Added tests for 429, 503 and exhausted         │  tool@0.1.0 · wait      waiting
    retries.                                                      │  approval
                                                                  │  ▸ 查看子代理会话（只读）
                                                                  │
                                                                  │
  ╭────────────────────────────────────────────────────────────╮  │  RTXUI prototype · mock data
  │  输入消息，/ 使用命令… (Enter 发送 · Shift+Enter 换行)     │  │
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `approval` — 审批卡：运行 `npm test -- --runInBand` 等待 y/Enter 允许或 n/Esc 拒绝（Busy 时 composer 置为禁用占位）

```text
 ◆ thinking │ Add retry handling to ...   opencode-go/glm-5.2   ctx 42.3k / 128k   waiting   ▤   ?
                                                                  │
                                                                  │  Add retry handling to fetch
  ┃ ⚙ Read src/api/client.ts · 182 lines ▸                        │  client
                                                                  │  ~/projects/demo/fetch-client
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │
                                                                  │  会话
    I found two gaps: no timeout handling and tests assume        │  model      opencode-go/glm-5.2
    fetch is called once. I'll add a bounded retry helper with    │  effort     high
    exponential backoff and jitter for idempotent requests,       │  status      waiting
    then extend the tests to cover 429/503 responses.             │  context    42.3k / 128k
                                                                  │  cache      86%
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │
                                                                  │  Todo
    Implemented `fetchWithRetry` with up to 4 attempts,           │  ☑ Inspect fetch client and
    250ms→2s exponential backoff and jitter; only idempotent      │    tests
    methods retry. Added tests for 429, 503 and exhausted         │  ◐ Add bounded retry policy
    retries.                                                      │  ☐ Cover 429/503 retries with
  ╭────────────────────────────────────────────────────────────╮  │    tests
  │  ⚠ 审批请求 Bash b3f1c9a2d4e8                              │  │  ☐ Run npm test and lint
  │                                                            │  │
  │   {"command":"npm test --                                  │  │  Tasks
  │   --runInBand","timeoutMs":120000}                         │  │  generation@0.1.0          done
  │                                                            │  │  tool@0.1.0 · wait      waiting
  │  ┌────────────────┐  ┌──────────────┐                      │  │  approval
  │  │ y / Enter 允许 │  │ n / Esc 拒绝 │                      │  │  ▸ 查看子代理会话（只读）
  │  └────────────────┘  └──────────────┘                      │  │
  ╰────────────────────────────────────────────────────────────╯  │
  ╭────────────────────────────────────────────────────────────╮  │  RTXUI prototype · mock data
  │ 等待审批：y/Enter 允许，n/Esc 拒绝                         │  │
  ╰────────────────────────────────────────────────────────────╯  │
  审批：y / Enter 允许 · n / Esc 拒绝      Ctrl+P 面板 · F1 帮助  │
```

### `model` — 模型选择弹层：筛选输入 + 模型列表（当前 ● / 无凭证 dim / 刷新 Ctrl+R / Esc 关闭）

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃  Add re╔════════════════════════════════════════════════════════════════════════════╗o fetch
  ┃  tests.║                                                                            ║
           ║ 选择模型                                                                   ║h-client
    I'll st║                                                                            ║
    suite. ║ ────────────────────────────────────────────────────────────────────────── ║
           ║                                                                            ║go/glm-5.2
  ┃ thinkin║ ╭────────────────────────────────────────────────────────────────────────╮ ║
           ║ │  筛选：名称 / provider / routeKey…                                     │ ║
  ┃ ⚙ Read ║ ╰────────────────────────────────────────────────────────────────────────╯ ║28k
           ║                                                                            ║
  ┃ ⚙ Read ║ ────────────────────────────────────────────────────────────────────────── ║
           ║  ●  GLM-5.2 opencode-go/glm-5.2 · 思考 / $0.20/M                           ║
    I found║     GLM-5.2 Air opencode-go/glm-5.2-air · 快速 / 免费                      ║nt and
    fetch i║     Kimi K2.5 opencode-go/kimi-k2.5 · 思考 / $0.15/M                       ║
    exponen║     MiniMax M3 opencode-go/minimax-m3 · 通用 / $0.10/M                     ║policy
    then ex║     Claude Sonnet 4.6 anthropic/claude-sonnet-4-6 · 思考 / 需凭证          ║ies with
           ║     GPT-5.3 Codex openai/gpt-5.3-codex · 思考 / 需凭证                     ║
  ┃ ✎ Edit ║     DeepSeek V4 opencode-go/deepseek-v4 · 思考 / $0.28/M                   ║int
           ║                                                                            ║
    Impleme║                                                                            ║
    250ms→2║                                                                            ║      done
    methods║                                                                            ║   waiting
    retries║                                                                            ║
           ║                                                                            ║读）
           ║                                                                            ║
           ║ 7 / 7 个模型 · ↑/↓ 选择 · Enter 切换 · Ctrl+R 刷新 · Esc 关闭              ║
  ╭────────║                                                                            ║ck data
  │ 模型选 ╚════════════════════════════════════════════════════════════════════════════╝
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `login-code` — OpenCode 登录卡（code 态，`--demo`）：大号验证码、验证链接、复制/打开链接/取消

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃  Add retry handling to the fetch client and update the        │  Add retry handling to fetch
  ┃  tests.                                                       │  client
                                                                  │  ~/projects/demo/fetch-client
    I'll start by reviewing the fetch client and its test         │
    suite.                                                        │  会话
           ╔════════════════════════════════════════════════════════════════════════════╗go/glm-5.2
  ┃ thinkin║                                                                            ║
           ║ OpenCode 登录 · code                                                       ║
  ┃ ⚙ Read ║                                                                            ║28k
           ║ ────────────────────────────────────────────────────────────────────────── ║
  ┃ ⚙ Read ║                                                                            ║
           ║ OpenCode Go                                                                ║
    I found║ WXYZ-4821                                                                  ║nt and
    fetch i║ https://opencode.ai/auth/device?code=WXYZ-4821                             ║
    exponen║                                                                            ║policy
    then ex║ ┌──────────────┐ ┌────────────┐ ┌──────────┐                               ║ies with
           ║ │ c 复制验证码 │ │ o 打开链接 │ │ Esc 取消 │                               ║
  ┃ ✎ Edit ║ └──────────────┘ └────────────┘ └──────────┘                               ║int
           ║                                                                            ║
    Impleme║ c 复制验证码 · o 打开验证链接 · Esc 取消                                   ║
    250ms→2║                                                                            ║      done
    methods╚════════════════════════════════════════════════════════════════════════════╝   waiting
    retries.                                                      │  approval
                                                                  │  ▸ 查看子代理会话（只读）
                                                                  │
                                                                  │
  ╭────────────────────────────────────────────────────────────╮  │  RTXUI prototype · mock data
  │ 登录对话框打开中…                                          │  │
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `inspect` — 检查面板：任务/文档/Recipe/事件四标签，1-4 切换，Esc 关闭

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃  Add re╔════════════════════════════════════════════════════════════════════════════╗o fetch
  ┃  tests.║                                                                            ║
           ║ 检查面板                                                                   ║h-client
    I'll st║                                                                            ║
    suite. ║ ────────────────────────────────────────────────────────────────────────── ║
           ║                                                                            ║go/glm-5.2
  ┃ thinkin║ ┌────────┐ ┌────────┐ ┌──────────┐ ┌────────┐                              ║
           ║ │  任务  │ │  文档  │ │  Recipe  │ │  事件  │                              ║
  ┃ ⚙ Read ║ └────────┘ └────────┘ └──────────┘ └────────┘                              ║28k
           ║                                                                            ║
  ┃ ⚙ Read ║ ────────────────────────────────────────────────────────────────────────── ║
           ║ t-12-0 generation@0.1.0 running phase=request                              ║
    I found║ t-13-0 tool@0.1.0 waiting waitingOn=signal:approval:b3f1c9a2d4e8           ║nt and
    fetch i║ t-13-1 tool@0.1.0 waiting waitingOn=signal:approval:77ab2f01c9de           ║
    exponen║ t-14-0 subagent@0.1.0 done result={ok:true}                                ║policy
    then ex║ t-15-0 compact@0.1.0 done summary=18 turns → 2.1k tokens                   ║ies with
           ║                                                                            ║
  ┃ ✎ Edit ║                                                                            ║int
           ║                                                                            ║
    Impleme║                                                                            ║
    250ms→2║                                                                            ║      done
    methods║                                                                            ║   waiting
    retries║                                                                            ║
           ║                                                                            ║读）
           ║                                                                            ║
           ║ 1-4 切换标签 · Esc 关闭                                                    ║
  ╭────────║                                                                            ║ck data
  │ 检查面 ╚════════════════════════════════════════════════════════════════════════════╝
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `subagent` — 子代理只读会话（Esc 返回）

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃  Add retry handling to the fetch client and update the        │  Add retry handling to fetch
  ┃  tests.╔════════════════════════════════════════════════════════════════════════════╗
           ║                                                                            ║h-client
    I'll st║ 子代理会话（只读）                                                         ║
    suite. ║                                                                            ║
           ║ ────────────────────────────────────────────────────────────────────────── ║go/glm-5.2
  ┃ thinkin║                                                                            ║
           ║ explore · 搜索 retry 相关测试与实现（subagent s-2）                        ║
  ┃ ⚙ Read ║                                                                            ║28k
           ║ ────────────────────────────────────────────────────────────────────────── ║
  ┃ ⚙ Read ║ ┃  Find existing retry/backoff helpers and tests in this repo.             ║
           ║                                                                            ║
    I found║   Searching for retry/backoff symbols across src and tests…                ║nt and
    fetch i║                                                                            ║
    exponen║ ┃ ⚙ Grep pattern="retry|backoff" · 7 matches ▸                             ║policy
    then ex║                                                                            ║ies with
           ║   Found src/utils/backoff.ts (exponential jitter helper) and               ║
  ┃ ✎ Edit ║   tests/utils/backoff.test.ts. No retry logic exists in the fetch client   ║int
           ║   yet.                                                                     ║
    Impleme║                                                                            ║
    250ms→2║                                                                            ║      done
    methods║                                                                            ║   waiting
    retries║                                                                            ║
           ║                                                                            ║读）
           ║ 只读视图 · Esc 返回                                                        ║
           ║                                                                            ║
  ╭────────╚════════════════════════════════════════════════════════════════════════════╝ck data
  │ 正在查看只读子代理会话…                                    │  │
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `queue` — 运行中排队：Enter 排队 follow_up、Ctrl+G steer，队列面板显示待处理输入

```text
 ◆ thinking │ Add retry handling to ...   opencode-go/glm-5.2   ctx 42.3k / 128k   running   ▤   ?
                                                                  │
  ┃ thinking 1.4s ▸                                               │  Add retry handling to fetch
                                                                  │  client
  ┃ ⚙ Read src/api/client.ts · 182 lines ▸                        │  ~/projects/demo/fetch-client
                                                                  │
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │  会话
                                                                  │  model      opencode-go/glm-5.2
    I found two gaps: no timeout handling and tests assume        │  effort     high
    fetch is called once. I'll add a bounded retry helper with    │  status      running
    exponential backoff and jitter for idempotent requests,       │  context    42.3k / 128k
    then extend the tests to cover 429/503 responses.             │  cache      86%
                                                                  │
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │  Todo
                                                                  │  ☑ Inspect fetch client and
    Implemented `fetchWithRetry` with up to 4 attempts,           │    tests
    250ms→2s exponential backoff and jitter; only idempotent      │  ◐ Add bounded retry policy
    methods retry. Added tests for 429, 503 and exhausted         │  ☐ Cover 429/503 retries with
    retries.                                                      │    tests
                                                                  │  ☐ Run npm test and lint
   ● streaming                                                    │
    ✻ Thinking about the request…                                 │  Tasks
    I'm updating the retry tests and checking edge cases for      │  generation@0.1.0          done
    429 responses▍                                                │  tool@0.1.0 · wait      waiting
──────────────────────────────────────────────────────────────────│  approval
  队列 · 待处理输入                                               │  ▸ 查看子代理会话（只读）
  follow_up Also add a test for Retry-After rounding.             │
  steer Keep the existing public API unchanged.                   │
  ╭────────────────────────────────────────────────────────────╮  │  RTXUI prototype · mock data
  │  输入消息，/ 使用命令… (Enter 发送 · Shift+Enter 换行)     │  │
  ╰────────────────────────────────────────────────────────────╯  │
  运行中 · Enter 排队 follow_up · Ctrl...  Ctrl+P 面板 · F1 帮助  │
```

### `help` — 帮助弹层：键位与命令一览（F1 或 /help）

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃  Add retry handling to the fetch client and update the        │  Add retry handling to fetch
  ┃  tests.╔════════════════════════════════════════════════════════════════════════════╗
           ║                                                                            ║h-client
    I'll st║ 快捷键与命令                                                               ║
    suite. ║                                                                            ║
           ║ ────────────────────────────────────────────────────────────────────────── ║go/glm-5.2
  ┃ thinkin║                                                                            ║
           ║ Enter                   发送输入（空闲 = prompt；运行中 = follow_up）      ║
  ┃ ⚙ Read ║ Shift+Enter             在输入框中换行（终端支持时）；粘贴多行也会保留换行 ║28k
           ║ Ctrl+G                  运行中发送 steer 引导当前回合                      ║
  ┃ ⚙ Read ║ Esc                     关闭弹层 / 拒绝审批 / 取消登录；不直接退出应用     ║
           ║ Ctrl+C                  运行中 abort；输入非空清空；空输入退出             ║
    I found║ Ctrl+P                  打开命令面板（模糊筛选命令）                       ║nt and
    fetch i║ Ctrl+O                  打开会话列表（筛选 / 打开 / 新建）                 ║
    exponen║ Ctrl+B                  切换右侧栏（会话信息 / Todo / Tasks / 快捷键）     ║policy
    then ex║ Ctrl+X                  leader 前缀：m 模型 · l 会话 · n 新建 · i 检查面板 ║ies with
           ║                         · p 命令面板 · b 侧栏 · q 退出                     ║
  ┃ ✎ Edit ║ F1                      打开本帮助                                         ║int
           ║ Tab                     slash 命令补全（输入 / 开头时）；否则移动焦点      ║
    Impleme║ PageUp / PageDown       滚动对话转录                                       ║
    250ms→2║ ↑ / ↓                   输入框为空时翻阅发送历史（弹层中移动选择）         ║      done
    methods║ y / Enter · n / Esc     审批卡：允许 / 拒绝                                ║   waiting
    retries║ 鼠标                    点击工具卡展开/折叠；点击 Todo                     ║
           ║                                                                            ║读）
           ║ Esc / Enter 关闭                                                           ║
           ║                                                                            ║
  ╭────────╚════════════════════════════════════════════════════════════════════════════╝ck data
  │ 帮助打开中…                                                │  │
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `uncertain` — effect_uncertain 卡：atMostOnce 结果不确定，retry / skip 操作

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃ thinking 1.4s ▸                                               │  Add retry handling to fetch
                                                                  │  client
  ┃ ⚙ Read src/api/client.ts · 182 lines ▸                        │  ~/projects/demo/fetch-client
                                                                  │
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │  会话
                                                                  │  model      opencode-go/glm-5.2
    I found two gaps: no timeout handling and tests assume        │  effort     high
    fetch is called once. I'll add a bounded retry helper with    │  status      idle
    exponential backoff and jitter for idempotent requests,       │  context    42.3k / 128k
    then extend the tests to cover 429/503 responses.             │  cache      86%
                                                                  │
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │  Todo
                                                                  │  ☑ Inspect fetch client and
    Implemented `fetchWithRetry` with up to 4 attempts,           │    tests
    250ms→2s exponential backoff and jitter; only idempotent      │  ◐ Add bounded retry policy
    methods retry. Added tests for 429, 503 and exhausted         │  ☐ Cover 429/503 retries with
    retries.                                                      │    tests
                                                                  │  ☐ Run npm test and lint
  ╭────────────────────────────────────────────────────────────╮  │
  │  ⚠ effect_uncertain key t-13-0:run:2 · class atMostOnce    │  │  Tasks
  │   工具执行中途崩溃，结果不确定：Bash `npm run build` 的    │  │  generation@0.1.0          done
  │   intent 已提交但结果未落盘。                              │  │  tool@0.1.0 · wait      waiting
  │  ┌─────────┐  ┌────────┐                                   │  │  approval
  │  │ ↻ retry │  │ → skip │                                   │  │  ▸ 查看子代理会话（只读）
  │  └─────────┘  └────────┘                                   │  │
  ╰────────────────────────────────────────────────────────────╯  │
  ╭────────────────────────────────────────────────────────────╮  │  RTXUI prototype · mock data
  │  输入消息，/ 使用命令… (Enter 发送 · Shift+Enter 换行)     │  │
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

## 与 opencode TUI 的对应关系与取舍

- 已对齐：顶部信息栏（会话/模型/上下文/状态）；可滚动转录 + 工具/思考折叠 + 审批/uncertain 卡；队列与 busy 发送语义；右侧栏 Todo/Tasks/子代理入口；模型/会话/命令面板/登录卡/检查面板/帮助弹层；Enter/Ctrl+G/Ctrl+C/Ctrl+P/Ctrl+B/Ctrl+X leader/F1 键位；鼠标点击与滚动；toast。
- 视觉调整（用户批准）：移除 user/assistant 文字标签（仅样式区分）；assistant 条目无左侧竖线/边框；thinking/tool/uncertain 保留标签。user 保留青色左重边 + 底色。
- 明确取舍：按用户指示**暂不做 stream Markdown 解析/高亮**，流式与最终回复按纯文本（`white-space: pre-wrap`）显示；后续可作为增强替换为 RTXUI `<markdown>`。
- 本页快照数据由 `--demo` 提供（mock 会话/模型/Todo/任务/登录事件/脚本化回复）；不调用 provider、不写会话日志、不读写凭证。正式模式（默认）状态全部来自 Host。
- 已发现的 RTXUI 交互约束：在 composer 之前用 `<if>` 增删兄弟节点会干扰 textarea 双向绑定（DOM 路径状态恢复），因此队列/失败条/审批卡/slash 面板改为稳定容器 + `.hidden{display:none}`；弹层关闭后通过条件分支重建 composer 以恢复 `autofocus`；程序化清空/回填 draft 需递增 `draft_epoch` 刷新 textarea。这些约束已写入 `docs/spec/tui.md`。

## 接线完成状态

1. `thinking_tui` 链接 `thinking_runtime`（`TuiBackend` 持有 `thinking::Host` + OS 建议锁单实例，锁文件记录真实 PID；`Host::create`/锁失败退出码 2）。
2. 事件循环：`Digest` 启动 `PostDelayedTask` 每 33ms 调 `Host::poll(128,0)` 并归约 `view.commit`/`live.patch`/`live.close`/`wake`/`task.changed`/`event`/`error` 到 UI 状态（只有 UI 线程改组件）；`TuiBackend::applyEvent` 是纯视图归约，`refreshRealState` 重建转录/侧栏/inspect。
3. 命令：`sendInput`（prompt/steer/follow_up）、`approval`、`abort`、`setModel/setEffort/setAccess`、`rename`、`compact`、`fork`、`export`（写文件并 toast）、`openView/loadEarlier/closeView`、`listSessions/createSession`、`invoke login/login_select/login_api_key/catalog`。慢 `invoke` 由专用工作线程 FIFO 执行，UI 不冻结；取消在飞 invoke 经 Host abort-cancel 标志唤醒退出，shutdown 先取消并 join 工作线程。
4. 事件/状态：runtime 对 invoke 的 `ctx.emit` 增加即时事件钩子（`code` 在设备流等待期间先到，提交后不重复），`event:login` 驱动登录卡六态、`event:models` 填模型目录，`usage`/`live.contextTokens` 更新状态栏，`live.partial`/`tools.*.output` 驱动纯文本流式与工具输出，工具/思考/审批/uncertain 卡由视图条目与 `live.pendingGate` 驱动。
5. 验证：`tests/tui_prototype_test.cpp`（`tui_prototype`，`--demo` 键鼠/弹层回归）+ `tests/tui_host_test.cpp`（`tui_host`，真实 Host slash/视图/登录即时事件/取消/SSE 流式+工具审批+允许完成）；新增 `src/demo/{backend,instance_lock}.{h,cpp}`、`json_util.h`；规格与状态见 `docs/spec/tui.md`。
