# Thinking 规格与接续指南（给任意实施 agent）

> 本目录是 `docs/plan.md` 的细化规格：任何 coding agent 读完本目录即可继续实施，不需要额外上下文。
> 先读 `AGENTS.md` → `AGENTS.instructions.md`（C++ 规约）→ `.agents/skills/modern-cpp/SKILL.md`，再读本目录。

## 1. 当前状态（截至最近一次提交）

已实现（在仓库里，可运行/可测试）：

| 路径 | 内容 |
|---|---|
| `src/runtime/textfile/` + `src/runtime/boundary/ffi.h` + `tests/hashline_test.cpp` | hashline 文本读写套件（Tag 指纹、patch 解析/应用、SnapshotStore、EditPatch、fs_ops、原子写）；CMake target `thinking_textfile`，`ctest` 通过 |
| `extensions/providers/opencode/*.ts`、`extensions/providers/inflight.ts`、`extensions/router.ts`、`extensions/effort.ts`、`extensions/providers/types.ts` | OpenCode Go/Zen 登录与认证后端（console/auth_store/login/catalog/usage/registry/route_auth + login_ui TUI 状态机） |
| `tests/support/engine/*.ts` + `tests/opencode/*.test.ts` | Bun 测试垫片（`engine:runtime/net/crypto/granted`，经 tsconfig `paths` 映射）+ 12 个单测 |
| `.agents/skills/modern-cpp/`、`AGENTS.instructions.md`、`.clang-format`、`.clang-tidy`、`cmake/ThinkingStrictWarnings.cmake`、`script/check-cpp-boundaries.py`、`script/lint-cpp.sh` | 工程规约与门禁 |

尚未实现：内核（log/fold/task/effect/recipe/view）、运行时（QuickJS/效应执行器/C ABI）、内建扩展、TUI、导出。按本文档从 S1 开始。

## 2. 构建与测试命令

```sh
# C++（vcpkg 清单模式；使用本机 vcpkg 根）
cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/Users/chenzhongrun/projects/dspo/Steer.app.vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build -j 8
(cd build && ctest --output-on-failure)
python3 script/check-cpp-boundaries.py
script/lint-cpp.sh [文件...]          # clang-format + clang-tidy（需 build/compile_commands.json）

# TS 扩展 / TUI 测试
bun install
bun test
bun run typecheck                      # tsc --noEmit
```

依赖（均免费商用）：xxhash（现有）；后续 S3 增加 quickjs-ng（FetchContent v0.18.0）、libuv、simdjson、libcurl、sqlite3（vcpkg 清单）；TUI 侧 ink/react/marked/cli-highlight（MIT）。

## 3. 文档索引

| 文档 | 内容 |
|---|---|
| `docs/plan.md` | 公理、目标分层、五阶段（S1–S5）与退出条件、已定决策 D1–D14、吸收清单 |
| `docs/spec/README.md`（本文） | 现状、命令、索引、通用约定（JSON/ID/命名/目录） |
| `docs/spec/log.md` | 日志文件格式、commit/op schema、校验、快照、只读打开、迁移、CRUD 规则 |
| `docs/spec/kernel.md` | SessionState/fold、entry/doc 词汇、Task 状态机/调度/所有权/等待/信号、Effect journal、Recipe、View 协议、fork/子会话 |
| `docs/spec/runtime.md` | 目标与公开 API（C++ 头 / C ABI）、Host 线程模型、QuickJS 池与确定性环境、engine:* 模块、效应 kind 表、providers（fs/process/net/llm-stream/mcp）、宿主 JSON 命令面、CLI |
| `docs/spec/extensions.md` | 扩展模型/打包、内建扩展规格（generation/tool/coding/codemode/subagent/approvals/compaction/spill/reminders/project_context/todo/mcp/opencode…）、系统提示词九段全文、压缩摘要提示词、重试分类表 |
| `docs/spec/tui.md` | Bun + Ink TUI：单进程 FFI 结构、消费的视图/命令协议、屏幕与键位、Stream Markdown 规则、登录卡（接 `login_ui.ts`） |
| `docs/spec/testing.md` | 七条不变量测法、混沌矩阵、fixture、各阶段验收清单 |
| `docs/tasks/README.md` + `docs/tasks/S1..S5.md` | **可委托任务卡**（48 个任务：目标/依赖/范围/要点/验收）、状态表、委托模板 |

## 4. 通用约定

### 4.1 JSON 与规范化哈希

- 全部持久化/协议 JSON 为 UTF-8；**数字必须是整数**（int64 范围内）；浮点禁止出现在内核持久化结构（扩展需要小数时自用整数微单位，如 `costMicros`）。
- `canonical(value)`：对象键按 **UTF-8 字节序**升序；无空白；字符串转义仅 `\"`、`\\`、控制字符 `<0x20`（小写 `\u00xx`），非 ASCII 原样 UTF-8；数组保持序；`-0` 写 `0`。
- 哈希函数统一 **XXH3_64bits**（libxxhash，已有依赖），输出 16 位小写 hex。适用：commit `crc`、`stateHash`、`bytesHash`；内容寻址（扩展 bundle、recipe 校验）同样用它（bundle 的 sha256 64hex 用于 registry hash，见 extensions.md）。
- 时间戳：`ts` 为 Unix epoch 毫秒（int64）。

### 4.2 命名与 ID

| 名称 | 格式 |
|---|---|
| sessionId | UUIDv7 小写带连字符（新建时生成） |
| entryId | `e-<seq>-<i>`（`i` 为该 commit 内 entry op 的 0 起序号） |
| taskId | `t-<seq>-<i>`（`i` 为该 commit 内 task create op 的 0 起序号） |
| recipeId | `r-<seq>-<i>` |
| effect key | `<taskId>:<phase>:<ordinal>`（ordinal 为该次 step 执行内第 n 次 effect 调用，0 起） |
| signal key | 字符串；约定：审批 `approval:<digest>`（digest = sha256(canonical({tool,args,paths?})) 前 32 hex），扩展自定用 `<ext>.<name>` |
| 扩展名/版本 | `^[a-z][a-z0-9-]*$`；语义化版本 `MAJOR.MINOR.PATCH`；引用写作 `name@version` |
| 文档名 | `^[a-z][a-z0-9_.-]*$`；扩展私有文档 `x.<ext>.<name>` |

### 4.3 目录规划（完成态）

```
include/thinking/{version.h, session.h, view.h, host.h, c_api.h}
src/kernel/{log/, state/, commit/, task/, effect/, signal/, recipe/, registry/, view/}
src/runtime/{boundary/, textfile/(已存在), js/, effect/, host/, clock/, loop/}
extensions/{builtin 与 providers 的 TS 源码；构建产物在 extensions/dist/}
tui/src/…                    # Bun + Ink（TS/React）
cli/                         # thinking_cli（C++）
tests/{…}                    # C++/TS/Python/混沌
docs/{plan.md, spec/*.md}
```

### 4.4 定义完成（DoD）

每个子任务提交前必须：`cmake --build build -j 8` 零警告、`ctest` 绿（相关用例）、`bun test` 绿、`bun run typecheck` 零错、`python3 script/check-cpp-boundaries.py` 通过、`script/lint-cpp.sh` 通过；新增机制必须在对应 spec 文档与 `docs/spec/testing.md` 的验收表里有名字与用例。

## 5. 接续顺序（从零继续时）

1. 读 `docs/plan.md` §1–§4（公理/七不变量）与 §9（决策）；从 `docs/tasks/README.md` 取第一个未勾选任务（T1.1 起）。
2. 按 `docs/spec/log.md` 实现 S1（内核 log/fold/commit/snapshot/只读/迁移），用 `docs/spec/testing.md` S1 验收。
3. 按 `docs/spec/kernel.md` 实现 S2（task/signal/effect/recipe/view 数据结构），用假 StepExecutor 跑状态机测试。
4. 按 `docs/spec/runtime.md` 实现 S3（QuickJS 池、效应执行器、C ABI/poll、CLI、最小 TUI），按 `docs/spec/tui.md` 建 `tui/` 最小壳。
5. 按 `docs/spec/extensions.md` 实现 S4（扩展模型与内建扩展、系统提示词/提醒/压缩、opencode 接线）。
6. 按 `docs/plan.md` S5 收尾（导出、跨端、文档、v0.1 tag）。
