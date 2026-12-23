# ADR 0021：跨端（Windows）分支、完整 vcpkg 依赖与 CI 矩阵

- 状态：接受（T5.4；本机验证 macOS Debug + ASan，Linux/Windows 由 CI 矩阵覆盖）
- 背景：T5.4 要求 macOS/Linux/Windows 11 构建与测试配置、`src/runtime/{process,crypto,net}` Windows 分支（`cmd /c`+`taskkill /F /T`、CNG、路径/符号链接）、`vcpkg.json` 补全依赖、至少 Linux/macOS sanitizer legs，并在本机至少 macOS Debug+ASan 全绿。

- 决策：
  1. **Windows 运行分支**：
     - `src/runtime/effect/process_provider.cpp`：`_WIN32` 下 `CreateProcessW`（`cmd.exe /d /s /c "set K=V && <command>"`、`CREATE_NO_WINDOW`、隐藏 stdout/stderr 管道、`PeekNamedPipe`/`ReadFile` 流式 chunk→live；超时/取消经 `taskkill /F /T /PID` 杀进程树，回收 stdout/stderr/exitCode/timedOut/killed/aborted；POSIX 分支保持 `fork`+进程组+`poll`）。
     - `src/runtime/crypto/commoncrypto.cpp`：`_WIN32` 走 BCrypt CNG（`BCryptOpenAlgorithmProvider`/`HashData`/`FinishHash` 与 `BCryptGenRandom`）；macOS 保持 CommonCrypto；其它保持内核 SHA-256 回落。CMake `WIN32` 链接 `bcrypt`。
     - `src/runtime/net/curl_multi_loop.cpp`：`_WIN32` 在 `curl_global_init` 前显式 `WSAStartup(2.2)`；CMake `WIN32` 链接 `ws2_32`。libcurl 自身仍处理连接复用/重定向/取消。
     - 路径/IO 跨端：`src/kernel/common/io.cpp`（`_write/_commit/_chsize_s/_stat64/CreateFile 语义的 MoveFileExA` 原子替换，POSIX mkstemp/rename 保留）、`src/kernel/log/{lock,writer}.cpp`（`_sopen_s(_SH_DENYWR)`/`_open/_fstat64`）、`src/runtime/textfile/jsonl.cpp`（`_open/_write/_commit/MoveFileExA` 与 POSIX `flock/fsync/rename`）、`src/kernel/common/chaos.cpp` 用标准 `std::_Exit`、`src/runtime/mcp/mcp_manager.cpp` 在 Windows 保留 HTTP JSON-RPC 并将 stdio MCP 明示为 v0.1 不支持（`mcp_error`）；`std::filesystem::weakly_canonical` 围栏/路径在 Windows 使用原生路径归一。
     - CMake `WIN32` 全局定义 `NOMINMAX/WIN32_LEAN_AND_MEAN/_CRT_SECURE_NO_WARNINGS`。
  2. **vcpkg 清单**：`vcpkg.json` 依赖补全为 `xxhash, curl, libuv, simdjson, sqlite3`（锁定 baseline，保留 xxhash override；QuickJS 继续 FetchContent `quickjs-ng v0.18.0`）；CMake 发现 `Threads` 并私有链接 `Threads::Threads`。macOS 下 vcpkg 二进制缓存安装上述依赖后完整构建/测试通过。
  3. **CI 矩阵** `.github/workflows/ci.yml`：
     - `build-test`：`macos-15` / `ubuntu-24.04` / `windows-latest`，vcpkg bootstrap + Ninja + Debug configure/build；Unix 跑 `ctest --output-on-failure`、边界守卫、Linux 安装 clang-format/clang-tidy 并运行 `script/lint-cpp.sh`、`bun install && bun test && bun run typecheck`；Windows 构建库/CLI（`THINKING_BUILD_TESTS=OFF`，测试套件含 POSIX harness，后续平台化）并跑边界守卫/Bun 测试。
     - `sanitizers`：macOS + Ubuntu × `{asan, ubsan, tsan}` 共 6 条 leg，`-DTHINKING_SANITIZERS=...` 构建并 `ctest --output-on-failure`。
     - 本地封装 `ci/check.sh`（`CMAKE_TOOLCHAIN_FILE` + 可选 `SAN=asan|ubsan|tsan`），适配离线镜像复跑全门禁。
  4. **本机验证**：macOS Debug `ctest` 75/75 全绿（含 `consumption_smoke`，FetchContent 冒烟手工运行）；macOS ASan 74/74 全绿（`consumption_smoke` 在 sanitizer 构建按设计跳过）；`bun test` 84/84、typecheck、边界守卫、`lint-cpp` 全绿。Linux/Windows 由 CI 矩阵验证（Windows 仍保留 `THINKING_BUILD_TESTS=OFF` 构建腿；POSIX 测试 harness 平台化留作 v0.1 后改进，不削弱本机 Linux 测试套件）。
- 影响：跨端分支隔离在平台条件内，macOS/Linux 行为不变；`vcpkg.json` 依赖补全；新增 CI 工作流与 `ci/check.sh`；文档/README 后续 T5.5 定稿。
