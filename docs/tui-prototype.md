# Thinking TUI 原型（RTXUI）复核稿

> 状态：**可交互原型待用户批准**（ADR 0024）。正式接线 Host/视图协议将在批准后进行；原型代码在 `src/tui/`（`src/tui/app.cpp`、`app.h`、`model.h`、`main.cpp`），仅链接 RTXUI（mock 数据 + 本地定时器），不读写真实会话/配置。

## 如何体验

```sh
# 构建（RTXUI v0.1.5 经 FetchContent 在首次配置时拉取）
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target thinking_tui -j 8

# 交互原型（推荐终端 ≥ 108x34；窄于 96 列侧栏自动隐藏）
./build/thinking_tui                    # 默认 chat 会话（mock）
./build/thinking_tui --demo approval    # 直达各画面：chat|empty|streaming|queue|approval|uncertain|
                                        #   model|sessions|login|login-code|inspect|help|subagent|palette

# Headless 文字核对（RTXUI_STRICT 把任何被忽略的模板/样式当错误；也可手工交互）
RTXUI_STRICT=1 RTXUI_HEADLESS=100x32 ./build/thinking_tui --demo chat < /dev/null
```

## 交互清单（可在原型中实际按键/点击体验）

- **会话/流式**：在 composer 输入并 `Enter` 发送 → 状态栏 `running`（脉动）、可见 `assistant ● streaming` 带 thinking 行与 `▍` 光标、文本按块流式追加；完成后触发审批卡；`y/Enter` 允许（追加 Bash 工具卡 + 结果文案 + toast），`n/Esc` 拒绝追加红色错误行。
- **队列/steer**：运行中 `Enter` 入队 `follow_up`，`Ctrl+G` 入队 `steer`；当前轮结束按 FIFO 投递为新的 user 行并继续模拟一轮；`Esc` 或 `Ctrl+C` 中止流式并显示 `runFailure=aborted`。
- **斜杠命令/补全**：输入 `/` 出现候选面板；`Tab` 补全；`/model`（打开模型弹层并筛选/切换）、`/effort`、`/access`、`/approval`、`/compact`、`/rename`、`/fork`、`/export`、`/login`、`/new`、`/sessions`、`/inspect`、`/help`、`/sidebar`、`/quit`；非法参数 toast 提示。
- **命令面板/会话/模型**：`Ctrl+P` 命令面板（筛选 + Enter 执行）；`Ctrl+O` 会话列表（筛选/打开/新建）；`Ctrl+X m` 或点击顶栏模型 pill 打开模型选择；`Ctrl+B` 开关侧栏。
- **登录卡**：`/login` 打开表单 → `j/k` 选择 provider、`a` 展开 API Key 输入（密码掩码）、`Enter` 发起设备码流程 → `c` 复制验证码（OSC 52）/`o` 打开链接/`Enter` 模拟授权成功 → `Esc` 关闭并自动恢复 composer 焦点。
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
  ┃ assistant                                                     │
  ┃  I'll start by reviewing the fetch client and its test        │  会话
  ┃  suite.                                                       │  model      opencode-go/glm-5.2
                                                                  │  effort     high
  ┃ thinking 1.4s ▸                                               │  status      idle
                                                                  │  context    42.3k / 128k
  ┃ ⚙ Read src/api/client.ts · 182 lines ▸                        │  cache      86%
                                                                  │
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │  Todo
                                                                  │  ☑ Inspect fetch client and
  ┃ assistant                                                     │    tests
  ┃  I found two gaps: no timeout handling and tests assume       │  ◐ Add bounded retry policy
  ┃  fetch is called once. I'll add a bounded retry helper with   │  ☐ Cover 429/503 retries with
  ┃  exponential backoff and jitter for idempotent requests,      │    tests
  ┃  then extend the tests to cover 429/503 responses.            │  ☐ Run npm test and lint
                                                                  │
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │  Tasks
                                                                  │  generation@1.0.0          done
  ┃ assistant                                                     │  tool@1.0.0 · wait      waiting
  ┃  Implemented `fetchWithRetry` with up to 4 attempts,          │  approval
  ┃  250ms→2s exponential backoff and jitter; only idempotent     │  ▸ 查看子代理会话（只读）
  ┃  methods retry. Added tests for 429, 503 and exhausted        │
  ┃  retries.                                                     │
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
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │  client
                                                                  │  ~/projects/demo/fetch-client
  ┃ assistant                                                     │
  ┃  I found two gaps: no timeout handling and tests assume       │  会话
  ┃  fetch is called once. I'll add a bounded retry helper with   │  model      opencode-go/glm-5.2
  ┃  exponential backoff and jitter for idempotent requests,      │  effort     high
  ┃  then extend the tests to cover 429/503 responses.            │  status      waiting
                                                                  │  context    42.3k / 128k
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │  cache      86%
                                                                  │
  ┃ assistant                                                     │  Todo
  ┃  Implemented `fetchWithRetry` with up to 4 attempts,          │  ☑ Inspect fetch client and
  ┃  250ms→2s exponential backoff and jitter; only idempotent     │    tests
  ┃  methods retry. Added tests for 429, 503 and exhausted        │  ◐ Add bounded retry policy
  ┃  retries.                                                     │  ☐ Cover 429/503 retries with
  ╭────────────────────────────────────────────────────────────╮  │    tests
  │  ⚠ 审批请求 Bash b3f1c9a2d4e8                              │  │  ☐ Run npm test and lint
  │                                                            │  │
  │   {"command":"npm test --                                  │  │  Tasks
  │   --runInBand","timeoutMs":120000}                         │  │  generation@1.0.0          done
  │                                                            │  │  tool@1.0.0 · wait      waiting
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
  ┃ assista║                                                                            ║
  ┃  I'll s║ ────────────────────────────────────────────────────────────────────────── ║
  ┃  suite.║                                                                            ║go/glm-5.2
           ║ ╭────────────────────────────────────────────────────────────────────────╮ ║
  ┃ thinkin║ │  筛选：名称 / provider / routeKey…                                     │ ║
           ║ ╰────────────────────────────────────────────────────────────────────────╯ ║28k
  ┃ ⚙ Read ║                                                                            ║
           ║ ────────────────────────────────────────────────────────────────────────── ║
  ┃ ⚙ Read ║  ●  GLM-5.2 opencode-go/glm-5.2 · 思考 / $0.20/M                           ║
           ║     GLM-5.2 Air opencode-go/glm-5.2-air · 快速 / 免费                      ║nt and
  ┃ assista║     Kimi K2.5 opencode-go/kimi-k2.5 · 思考 / $0.15/M                       ║
  ┃  I foun║     MiniMax M3 opencode-go/minimax-m3 · 通用 / $0.10/M                     ║policy
  ┃  fetch ║     Claude Sonnet 4.6 anthropic/claude-sonnet-4-6 · 思考 / 需凭证          ║ies with
  ┃  expone║     GPT-5.3 Codex openai/gpt-5.3-codex · 思考 / 需凭证                     ║
  ┃  then e║     DeepSeek V4 opencode-go/deepseek-v4 · 思考 / $0.28/M                   ║int
           ║                                                                            ║
  ┃ ✎ Edit ║                                                                            ║
           ║                                                                            ║      done
  ┃ assista║                                                                            ║   waiting
  ┃  Implem║                                                                            ║
  ┃  250ms→║                                                                            ║读）
  ┃  method║                                                                            ║
  ┃  retrie║ 7 / 7 个模型 · ↑/↓ 选择 · Enter 切换 · Ctrl+R 刷新 · Esc 关闭              ║
  ╭────────║                                                                            ║ck data
  │ 模型选 ╚════════════════════════════════════════════════════════════════════════════╝
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `login-code` — OpenCode 登录卡（code 态）：大号验证码、验证链接、复制/打开/模拟完成/取消

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃  Add retry handling to the fetch client and update the        │  Add retry handling to fetch
  ┃  tests.                                                       │  client
                                                                  │  ~/projects/demo/fetch-client
  ┃ assistant                                                     │
  ┃  I'll start by reviewing the fetch client and its test        │  会话
  ┃  suite.╔════════════════════════════════════════════════════════════════════════════╗go/glm-5.2
           ║                                                                            ║
  ┃ thinkin║ OpenCode 登录 · code                                                       ║
           ║                                                                            ║28k
  ┃ ⚙ Read ║ ────────────────────────────────────────────────────────────────────────── ║
           ║                                                                            ║
  ┃ ⚙ Read ║ OpenCode Go                                                                ║
           ║ WXYZ-4821                                                                  ║nt and
  ┃ assista║ https://opencode.ai/auth/device?code=WXYZ-4821                             ║
  ┃  I foun║                                                                            ║policy
  ┃  fetch ║ ┌──────────────┐ ┌────────────┐ ┌────────────────────┐ ┌──────────┐        ║ies with
  ┃  expone║ │ c 复制验证码 │ │ o 打开链接 │ │ Enter 模拟授权完成 │ │ Esc 取消 │        ║
  ┃  then e║ └──────────────┘ └────────────┘ └────────────────────┘ └──────────┘        ║int
           ║                                                                            ║
  ┃ ✎ Edit ║ c 复制验证码 · o 打开验证链接 · Enter 模拟授权完成 · Esc 取消              ║
           ║                                                                            ║      done
  ┃ assista╚════════════════════════════════════════════════════════════════════════════╝   waiting
  ┃  Implemented `fetchWithRetry` with up to 4 attempts,          │  approval
  ┃  250ms→2s exponential backoff and jitter; only idempotent     │  ▸ 查看子代理会话（只读）
  ┃  methods retry. Added tests for 429, 503 and exhausted        │
  ┃  retries.                                                     │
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
  ┃ assista║                                                                            ║
  ┃  I'll s║ ────────────────────────────────────────────────────────────────────────── ║
  ┃  suite.║                                                                            ║go/glm-5.2
           ║ ┌────────┐ ┌────────┐ ┌──────────┐ ┌────────┐                              ║
  ┃ thinkin║ │  任务  │ │  文档  │ │  Recipe  │ │  事件  │                              ║
           ║ └────────┘ └────────┘ └──────────┘ └────────┘                              ║28k
  ┃ ⚙ Read ║                                                                            ║
           ║ ────────────────────────────────────────────────────────────────────────── ║
  ┃ ⚙ Read ║ t-12-0 generation@1.0.0 running phase=request                              ║
           ║ t-13-0 tool@1.0.0 waiting waitingOn=signal:approval:b3f1c9a2d4e8           ║nt and
  ┃ assista║ t-13-1 tool@1.0.0 waiting waitingOn=signal:approval:77ab2f01c9de           ║
  ┃  I foun║ t-14-0 subagent@1.0.0 done result={ok:true}                                ║policy
  ┃  fetch ║ t-15-0 compact@1.0.0 done summary=18 turns → 2.1k tokens                   ║ies with
  ┃  expone║                                                                            ║
  ┃  then e║                                                                            ║int
           ║                                                                            ║
  ┃ ✎ Edit ║                                                                            ║
           ║                                                                            ║      done
  ┃ assista║                                                                            ║   waiting
  ┃  Implem║                                                                            ║
  ┃  250ms→║                                                                            ║读）
  ┃  method║                                                                            ║
  ┃  retrie║ 1-4 切换标签 · Esc 关闭                                                    ║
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
  ┃ assista║ 子代理会话（只读）                                                         ║
  ┃  I'll s║                                                                            ║
  ┃  suite.║ ────────────────────────────────────────────────────────────────────────── ║go/glm-5.2
           ║                                                                            ║
  ┃ thinkin║ explore · 搜索 retry 相关测试与实现（subagent s-2）                        ║
           ║                                                                            ║28k
  ┃ ⚙ Read ║ ────────────────────────────────────────────────────────────────────────── ║
           ║ ┃ you                                                                      ║
  ┃ ⚙ Read ║ ┃  Find existing retry/backoff helpers and tests in this repo.             ║
           ║                                                                            ║nt and
  ┃ assista║ ┃ assistant                                                                ║
  ┃  I foun║ ┃  Searching for retry/backoff symbols across src and tests…               ║policy
  ┃  fetch ║                                                                            ║ies with
  ┃  expone║ ┃ ⚙ Grep pattern="retry|backoff" · 7 matches                               ║
  ┃  then e║                                                                            ║int
           ║ ┃ assistant                                                                ║
  ┃ ✎ Edit ║ ┃  Found src/utils/backoff.ts (exponential jitter helper) and              ║
           ║ ┃  tests/utils/backoff.test.ts. No retry logic exists in the fetch client  ║      done
  ┃ assista║ ┃  yet.                                                                    ║   waiting
  ┃  Implem║                                                                            ║
  ┃  250ms→║                                                                            ║读）
  ┃  method║ 只读视图 · Esc 返回                                                        ║
  ┃  retrie║                                                                            ║
  ╭────────╚════════════════════════════════════════════════════════════════════════════╝ck data
  │ 正在查看只读子代理会话…                                    │  │
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `queue` — 运行中排队：Enter 排队 follow_up、Ctrl+G steer，队列面板显示待处理输入

```text
 ◆ thinking │ Add retry handling to ...   opencode-go/glm-5.2   ctx 42.3k / 128k   running   ▤   ?
                                                                  │
  ┃ ⚙ Read src/api/client.ts · 182 lines ▸                        │  Add retry handling to fetch
                                                                  │  client
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │  ~/projects/demo/fetch-client
                                                                  │
  ┃ assistant                                                     │  会话
  ┃  I found two gaps: no timeout handling and tests assume       │  model      opencode-go/glm-5.2
  ┃  fetch is called once. I'll add a bounded retry helper with   │  effort     high
  ┃  exponential backoff and jitter for idempotent requests,      │  status      running
  ┃  then extend the tests to cover 429/503 responses.            │  context    42.3k / 128k
                                                                  │  cache      86%
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │
                                                                  │  Todo
  ┃ assistant                                                     │  ☑ Inspect fetch client and
  ┃  Implemented `fetchWithRetry` with up to 4 attempts,          │    tests
  ┃  250ms→2s exponential backoff and jitter; only idempotent     │  ◐ Add bounded retry policy
  ┃  methods retry. Added tests for 429, 503 and exhausted        │  ☐ Cover 429/503 retries with
  ┃  retries.                                                     │    tests
                                                                  │  ☐ Run npm test and lint
  ┃ assistant ● streaming                                         │
  ┃  ✻ Thinking about the request…                                │  Tasks
  ┃  I'm updating the retry tests and checking edge cases for     │  generation@1.0.0          done
  ┃  429 responses▍                                               │  tool@1.0.0 · wait      waiting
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
  ┃ assista║ 快捷键与命令                                                               ║
  ┃  I'll s║                                                                            ║
  ┃  suite.║ ────────────────────────────────────────────────────────────────────────── ║go/glm-5.2
           ║                                                                            ║
  ┃ thinkin║ Enter                   发送输入（空闲 = prompt；运行中 = follow_up）      ║
           ║ Shift+Enter             在输入框中换行（终端支持时）；粘贴多行也会保留换行 ║28k
  ┃ ⚙ Read ║ Ctrl+G                  运行中发送 steer 引导当前回合                      ║
           ║ Esc                     关闭弹层 / 拒绝审批 / 取消登录；不直接退出应用     ║
  ┃ ⚙ Read ║ Ctrl+C                  运行中 abort；输入非空清空；空输入退出             ║
           ║ Ctrl+P                  打开命令面板（模糊筛选命令）                       ║nt and
  ┃ assista║ Ctrl+O                  打开会话列表（筛选 / 打开 / 新建）                 ║
  ┃  I foun║ Ctrl+B                  切换右侧栏（会话信息 / Todo / Tasks / 快捷键）     ║policy
  ┃  fetch ║ Ctrl+X                  leader 前缀：m 模型 · l 会话 · n 新建 · i 检查面板 ║ies with
  ┃  expone║                         · p 命令面板 · b 侧栏 · q 退出                     ║
  ┃  then e║ F1                      打开本帮助                                         ║int
           ║ Tab                     slash 命令补全（输入 / 开头时）；否则移动焦点      ║
  ┃ ✎ Edit ║ PageUp / PageDown       滚动对话转录                                       ║
           ║ ↑ / ↓                   输入框为空时翻阅发送历史（弹层中移动选择）         ║      done
  ┃ assista║ y / Enter · n / Esc     审批卡：允许 / 拒绝                                ║   waiting
  ┃  Implem║ 鼠标                    点击工具卡展开/折叠；点击 Todo                     ║
  ┃  250ms→║                                                                            ║读）
  ┃  method║ Esc / Enter 关闭                                                           ║
  ┃  retrie║                                                                            ║
  ╭────────╚════════════════════════════════════════════════════════════════════════════╝ck data
  │ 帮助打开中…                                                │  │
  ╰────────────────────────────────────────────────────────────╯  │
  Enter 发送 · Shift+Enter 换行 · / 命...  Ctrl+P 面板 · F1 帮助  │
```

### `uncertain` — effect_uncertain 卡：atMostOnce 结果不确定，retry / skip 操作

```text
 ◆ thinking │ Add retry handling to fet...   opencode-go/glm-5.2   ctx 42.3k / 128k   idle   ▤   ?
                                                                  │
  ┃ ⚙ Read src/api/client.ts · 182 lines ▸                        │  Add retry handling to fetch
                                                                  │  client
  ┃ ⚙ Read tests/api/client.test.ts · 96 lines ▸                  │  ~/projects/demo/fetch-client
                                                                  │
  ┃ assistant                                                     │  会话
  ┃  I found two gaps: no timeout handling and tests assume       │  model      opencode-go/glm-5.2
  ┃  fetch is called once. I'll add a bounded retry helper with   │  effort     high
  ┃  exponential backoff and jitter for idempotent requests,      │  status      idle
  ┃  then extend the tests to cover 429/503 responses.            │  context    42.3k / 128k
                                                                  │  cache      86%
  ┃ ✎ Edit src/api/client.ts · +42 −6 ▸                           │
                                                                  │  Todo
  ┃ assistant                                                     │  ☑ Inspect fetch client and
  ┃  Implemented `fetchWithRetry` with up to 4 attempts,          │    tests
  ┃  250ms→2s exponential backoff and jitter; only idempotent     │  ◐ Add bounded retry policy
  ┃  methods retry. Added tests for 429, 503 and exhausted        │  ☐ Cover 429/503 retries with
  ┃  retries.                                                     │    tests
                                                                  │  ☐ Run npm test and lint
  ╭────────────────────────────────────────────────────────────╮  │
  │  ⚠ effect_uncertain key t-13-0:run:2 · class atMostOnce    │  │  Tasks
  │   工具执行中途崩溃，结果不确定：Bash `npm run build` 的    │  │  generation@1.0.0          done
  │   intent 已提交但结果未落盘。                              │  │  tool@1.0.0 · wait      waiting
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
- 明确取舍：按用户指示**暂不做 stream Markdown 解析/高亮**，流式与最终回复按纯文本（`white-space: pre-wrap`）显示；后续可作为增强替换为 RTXUI `<markdown>`。
- 原型数据全部为 mock（会话/模型/Todo/任务/登录事件/脚本化回复）；不调用 provider、不写会话日志、不读写凭证。
- 已发现的 RTXUI 交互约束：在 composer 之前用 `<if>` 增删兄弟节点会干扰 textarea 双向绑定（DOM 路径状态恢复），因此队列/失败条/审批卡/slash 面板改为稳定容器 + `.hidden{display:none}`；弹层关闭后通过条件分支重建 composer 以恢复 `autofocus`。这些约束已写入 `docs/spec/tui.md`。

## 批准后接线范围（预览）

1. `thinking_tui` 链接 `thinking_runtime`，`Host::create`（按 CLI 参数/环境注入 `sessionsRoot`、扩展目录、OpenCode 凭证存储路径）；OS 建议锁单实例。
2. 事件循环：后台线程 `Host::poll` → `rtxui::PostTask` → 视图归约（view.commit/live.patch/wake/task.changed/event/error）→ 当前 UI 组件；命令统一经 `Host::submit`（sendInput/steer/follow_up、approval、abort、setModel/setEffort/setAccess、compact、rename、fork、export、invoke(login*)、openView/listSessions/createSession/loadEarlier/fillGap）。
3. 登录卡消费 `event:login` 真实状态机；模型目录消费 `event:models`；usage/title/recipe 文档进状态栏与检查面板；流式 `partial` 与 `tools.*.output` 驱动纯文本流式区与工具卡。
4. 原型 `--demo` 仅保留作 UI 冒烟；接线完成后补齐 Host 端到端 UI 测试与全量门禁。

请确认：**是否批准按以上原型（布局/交互/弹层/键位）进入正式接线？** 如需调整（例如默认主题、侧栏宽度、键位、弹层布局或是否启用 Markdown 渲染），请指出，我先改原型再接线。
