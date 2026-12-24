# ADR 0025：三块制品拆分与宿主提供 QuickJS-ng

- 状态：接受（2026-12-24）
- 背景：宿主（如 Steer.app）需要按需消费内核或完整 runtime，并且最终 app 中只允许存在一份 QuickJS-ng 代码（宿主 MermaidService 与 thinking runtime 共用）。同时消费方不能引入 Bun；此前 runtime 无条件 FetchContent QuickJS、安装树私带 `libqjs.a`、prelude 运行时读源码路径、CMake 包为单个 `thinking` 包，均阻碍独立发布与打包。
- 决策：
  1. **三块制品**：`thinking-kernel`（仅 xxHash；`src/export/*` 编入内核；`find_package(thinking-kernel CONFIG)` 导出 `thinking::kernel`）、`thinking-runtime`（`thinking::runtime`/`thinking::textfile`/`thinking::c`；依赖同版本 kernel、curl、SQLite3、Threads 与宿主 QuickJS target；`find_package(thinking-runtime CONFIG)`）、`thinking-extensions`（`share/thinking/extensions/{manifest.json,*.js}` 预构建数据制品，每 JS 文件一个自包含扩展；消费方零 Bun）。`cmake --install` 使用对应 `thinking-kernel`/`thinking-runtime`/`thinking-extensions` 组件。
  2. **QuickJS-ng 宿主提供契约**：runtime 在消费时必须拿到宿主提供的 `QuickJS::qjs`（兼容 `qjs` 或 `THINKING_QUICKJS_TARGET`）target，版本钉 v0.18.0（编译期 `QJS_VERSION_*` 校验）；被消费时不 FetchContent、不安装 `libqjs`/`thinking_qjs`；包配置检查 target 存在。顶层独立构建（CLI/demo/测试）默认 `THINKING_QUICKJS_BOOTSTRAP=ON`，固定 URL+SHA256 自举 QuickJS-ng v0.18.0，仅作开发便利。
  3. **构建开关分层**：`THINKING_BUILD_RUNTIME`（OFF 时仅内核，不 require QuickJS/CURL/SQLite3/Bun）、`THINKING_BUILD_C_API`、`THINKING_INSTALL`（顶层 ON / 被消费 OFF）、`THINKING_QUICKJS_BOOTSTRAP`（顶层 ON / 被消费 OFF）、`THINKING_EXTENSIONS_PREBUILT_DIR`；既有 `THINKING_BUILD_{CLI,TESTS,EXTENSIONS,TUI}` 被消费默认 OFF。
  4. **运行期资源自包含**：主 prelude 与 codemode 沙箱 prelude 经 `cmake/EmbedText.cmake` 在构建期生成头文件嵌入 `thinking_runtime`；扩展由 `HostOptions.builtinsBundlePath`/`extensionsDir` 注入；`SQLite3::SQLite3` 替代绝对库路径改善安装导出可重定位性。
  5. **冒烟覆盖**：安装态独立工程分别消费 `thinking-kernel`、`thinking-runtime`、C ABI，并断言安装树无 `libqjs`；FetchContent 冒烟由宿主先提供 `QuickJS::qjs`，验证 runtime 不会第二次拉取 QuickJS。
- 影响：破坏旧单包 `find_package(thinking CONFIG)` 消费面（迁移见 `docs/consumption.md`）；CLI/demo/测试顶层行为不变；`thinking::runtime` 最终二进制不再内嵌 QuickJS 实现，由宿主链接同一份 `qjs`。
