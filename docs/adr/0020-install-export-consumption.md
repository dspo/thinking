# ADR 0020：安装/CMake 包导出与消费冒烟

- 状态：接受（T5.3）
- 背景：v0.1 需支持宿主以 `find_package(thinking CONFIG)` 或 `FetchContent` 消费 `thinking::kernel`/`thinking::runtime`、C ABI 共享库与内建扩展 bundle，同时避免第三方依赖目标污染宿主且被消费时构建开关默认 OFF。

- 决策：
  1. **CMake 导出目标**：为 `thinking_kernel`/`thinking_runtime`/`thinking_textfile`/`thinking_c` 设 `EXPORT_NAME`（`kernel`/`runtime`/`textfile`/`c`）并加构建树别名 `thinking::c`；`install(TARGETS ... EXPORT thinkingTargets)` 安装静态库、`libthinking_c`（`@rpath` install_name）、`libqjs.a`（私有实现细节，通过 `$<INSTALL_INTERFACE:thinking_qjs>` 由包配置定义私有导入目标）与 CLI。`include/thinking/` 与 `src/kernel/**/*.h`（安装为 `include/kernel/`）随包安装；内建 bundle `extensions/dist/*.js + manifest.json` 安装到 `${prefix}/share/thinking/extensions`。
  2. **包配置**：`cmake/thinkingConfig.cmake.in`（`@PACKAGE_INIT@`）：
     - `find_dependency(Threads)`、`find_dependency(CURL)`（导出接口仅引用 `CURL::libcurl`，由宿主包解析，不导出/覆盖宿主 CURL 目标）；
     - xxHash 先 `find_package(xxHash CONFIG QUIET)` 复用宿主目标；缺失时 `find_library(xxhash)` 创建 `xxHash::xxhash` 导入回落；
     - 定义 `thinking_qjs` 私有导入库（`find_library` 于安装前缀 `lib/`）；导出 `THINKING_BUILTINS_DIR`/`THINKING_BUILTINS_MANIFEST` 供宿主传入 `HostOptions.builtinsBundlePath`；
     - `thinkingConfigVersion.cmake` 使用 `SameMinorVersion`（0.x minor 可能不兼容；消费方建议钉精确 tag）。
  3. **开关与依赖**：四个 `option(THINKING_BUILD_{CLI,TESTS,EXTENSIONS,TUI} ... ${PROJECT_IS_TOP_LEVEL})` 在 FetchContent 被消费时默认 OFF；`THINKING_BUILD_EXTENSIONS=OFF` 时不运行 esbuild、无默认 bundle，由宿主注入。QuickJS 固定 FetchContent v0.18.0（可预置 `FETCHCONTENT_SOURCE_DIR_QUICKJS_NG` 离线镜像）；xxHash/libcurl/SQLite 走 `find_package`/`find_library`。SQLite3 目前链接检测到的库绝对路径（后续跨端可再包一层导入目标）。
  4. **消费冒烟**：`tests/consumption_smoke/` 独立 CMake 工程（默认 `find_package(thinking CONFIG REQUIRED)`；`-DCONSUMPTION_SMOKE_USE_FETCHCONTENT=ON -DTHINKING_SOURCE_DIR=...` 可切 FetchContent 并校验四个开关默认 OFF）：
     - `main.cpp`：`thinking::runtime` + `Host::create`（使用安装的 `THINKING_SMOKE_BUILTINS` manifest，验证安装扩展可加载）+ `listSessions`；
     - `capi_smoke.cpp`：`thinking::c` 动态库 `thinking_host_new/submit/free` 的 `listSessions`；
     - `run_smoke.py`（ctest `consumption_smoke`，仅非 sanitizer 构建）：`cmake --install build --prefix <tmp>` → 校验 66 个安装产物（头/配置/3 静态库/C 共享库/CLI/扩展 manifest+bundles）→ 配置/构建/运行上述两个独立程序。FetchContent 模式已本地手工冒烟（`build-smoke-fc`，list sessions=0）。
  5. **文档**：新增 `docs/consumption.md`：安装树、`find_package` / `FetchContent` / C ABI 示例、依赖复用策略、全部宿主注入项（sessionsRoot/extensionsDir/builtinsBundlePath/grantedFiles/grantedStores/clock/platform/shell）、版本分层（库 semver、C ABI v1、log format v1、扩展 `name@version`、宿主 JSON 协议）与升级建议。
- 影响：新增安装规则与包配置、smoke 工程与文档；非消费构建/运行时行为不变（新增 `thinking::c` 别名与 qjs 链接表达式；核心测试 75 项含 consumption_smoke 全绿）。
