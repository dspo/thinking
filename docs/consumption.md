# Thinking 库消费指南（v0.1.x 制品拆分版）

本仓提供可嵌入的 durable agent kernel / runtime（C++23 静态库）、C ABI 共享库，以及独立的内建扩展资源包。发布形态拆成三块制品，宿主按需依赖：

| 制品 | 内容 | 宿主依赖 |
|---|---|---|
| **thinking-kernel** | 内核静态库（log/fold/task/effect/signal/recipe/view/export/fork/session）+ 公开头；CMake 包 `thinking-kernel`，目标 `thinking::kernel` | 仅 xxHash + Threads（CMake）；**无 QuickJS / CURL / SQLite3 / Bun** |
| **thinking-runtime** | QuickJS 求值池、Host、effect providers、LLM、textfile、C ABI（可选）；CMake 包 `thinking-runtime`，目标 `thinking::runtime` / `thinking::textfile` / `thinking::c` | `thinking-kernel` 同版本；**宿主提供 QuickJS-ng v0.18.0 target**；CURL、SQLite3、Threads；**无 Bun** |
| **thinking-extensions** | 预构建内建扩展资源：`manifest.json` + 每扩展一个自包含 JS 文件 | 运行期由宿主注入路径（通常打进 app bundle 资源）；**无 Bun** |

> 设计决策：**QuickJS-ng 由最终宿主提供唯一一份**（如 Steer.app 根工程同时供 MermaidService 与 `thinking::runtime` 使用），`thinking-runtime` 不内嵌、不再 FetchContent。Bun/esbuild 只存在于 thinking 维护者的发布流水线，用于生成 `thinking-extensions`；消费方不需要 Bun。
>
> 运行时资源自包含：主 prelude 与 codemode 沙箱 prelude 在编译期嵌入 `thinking_runtime`，不再依赖源码树路径。

### GitHub Release 资产（推送 `v*` tag 触发）

`.github/workflows/release.yml` 在 tag 推送时构建并发布（tag 版本必须与 `CMakeLists.txt` 的 `project(VERSION ...)` 一致，资产附带 `SHA256SUMS`）：

| 资产 | 说明 |
|---|---|
| `thinking-kernel-<version>-<os>-<arch>.tar.gz` | `thinking-kernel` 组件安装树（prefix 相对路径） |
| `thinking-runtime-<version>-<os>-<arch>.tar.gz` | `thinking-runtime` 组件安装树（不含 QuickJS；需与 kernel 解压到同一 prefix） |
| `thinking-extensions-<version>.tar.gz` | 平台无关的扩展资源（`share/thinking/extensions` + `share/doc/thinking`） |

本地复现打包：`python3 script/package-release.py --build-dir build --out-dir dist --version 0.1.0 --platform macos-arm64`。

## 1. 安装与制品组件（`cmake --install`）

顶层构建默认 `THINKING_INSTALL=ON`；作为子项目被消费时默认 OFF。按组件安装：

```sh
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
cmake --build build -j 8

# 三个安装组件（前两个装到同一 prefix，runtime 依赖 kernel 的 CMake 包）
cmake --install build --prefix /opt/thinking --component thinking-kernel
cmake --install build --prefix /opt/thinking --component thinking-runtime
cmake --install build --prefix /opt/thinking --component thinking-extensions
```

各组件产物（`<prefix>`）：

| 组件 | 路径 | 内容 |
|---|---|---|
| `thinking-kernel` | `include/thinking/{version,export,session}.h`、`include/kernel/**`、`lib/libthinking_kernel.a`（平台扩展名按系统）、`lib/cmake/thinking-kernel/*` | 内核头/库/CMake 包 |
| `thinking-runtime` | `include/thinking/{host,c_api}.h`、`lib/libthinking_runtime.a`、`lib/libthinking_textfile.a`、`lib/libthinking_c.{dylib,so}`（Windows `bin/thinking_c.dll`）、`lib/cmake/thinking-runtime/*`、`bin/thinking_cli`（若构建） | runtime 头/库/CMake 包；**不含 QuickJS 头/库**；prelude 已嵌入二进制 |
| `thinking-extensions` | `share/thinking/extensions/{manifest.json,*.js}` | 预构建内建扩展资源；每 JS 文件是一个完整扩展（IIFE） |

若 `THINKING_BUILD_C_API=OFF`，`thinking_c` 与 `c_api.h` 不安装；若 `THINKING_EXTENSIONS_PREBUILT_DIR=<dir>` 指定了预构建目录，则 `thinking-extensions` 从该目录打包而非运行 Bun。

## 2. 宿主提供 QuickJS-ng（必须遵守的契约）

`thinking-runtime` 要求宿主在 `find_package(thinking-runtime)` 或 `FetchContent_MakeAvailable(thinking)` **之前**提供一个 CMake target：

- 名称：**`QuickJS::qjs`**（也兼容已存在的 `qjs`，配置时会创建 `QuickJS::qjs` alias）；
- 版本：**QuickJS-ng v0.18.0**（与 `thinking` 的 JS 语义、扩展、未来字节码绑定）；
- 头文件：与库同一构建产生的 `quickjs.h`，include 目录以 SYSTEM 方式暴露；
- 链接属性：平台所需系统库（Threads、`dl`、`m` 等）随 target 传递；若链接 `thinking::c` 共享库，`qjs` 需以 `POSITION_INDEPENDENT_CODE=ON` 构建。

宿主示例（Steer.app 场景：根工程只引入一次，MermaidService 与 `thinking::runtime` 共用）：

```cmake
# 任选其一：宿主自行 find_package(quickjs-ng CONFIG REQUIRED) / FetchContent / 预编译包
# 下例为 FetchContent（版本/URL_HASH 双锚）
include(FetchContent)
set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_CLI_STATIC OFF CACHE BOOL "" FORCE)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_Declare(quickjs_ng
  URL https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.18.0.tar.gz
  URL_HASH SHA256=28bcd89aa3683fd2a946537e5ce3f11cc46b5cbf3383c7561aaef3df5ff9f1dd
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(quickjs_ng)
if(NOT TARGET QuickJS::qjs)
  add_library(QuickJS::qjs ALIAS qjs)
endif()

# thinking 消费侧
set(THINKING_BUILD_RUNTIME ON CACHE BOOL "" FORCE)   # 只要内核时设 OFF
FetchContent_Declare(thinking GIT_REPOSITORY <repo-url> GIT_TAG v0.1.0)
FetchContent_MakeAvailable(thinking)
target_link_libraries(Steer PRIVATE thinking::runtime)
target_link_libraries(Steer PRIVATE QuickJS::qjs)     # MermaidService 同款共用
```

被消费时若既没有宿主 target、又未显式开启 `THINKING_QUICKJS_BOOTSTRAP=ON`，配置会直接失败并给出提示，绝不会静默拉第二份 QuickJS。

顶层独立构建（CLI / demo / 测试）默认 `THINKING_QUICKJS_BOOTSTRAP=ON`：当未检测到宿主 target 时，用它自己的固定 FetchContent 拉取 QuickJS-ng v0.18.0（URL+SHA256）作为开发自举；这只是一个开发便利，不改变宿主提供契约。`THINKING_QUICKJS_TARGET=<target>` 可显式指定宿主 target 名。

## 3. `find_package` 消费（安装态）

```cmake
cmake_minimum_required(VERSION 3.24)
project(my_agent LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 1) 宿主先提供 QuickJS-ng（自行创建 QuickJS::qjs target）
add_library(QuickJS::qjs UNKNOWN IMPORTED)
set_target_properties(QuickJS::qjs PROPERTIES
  IMPORTED_LOCATION "/path/to/libqjs.a"
  INTERFACE_INCLUDE_DIRECTORIES "/path/to/quickjs-ng"
  INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "/path/to/quickjs-ng")

# 2) 只依赖内核（不要求 CURL/SQLite3/QuickJS）
find_package(thinking-kernel CONFIG REQUIRED)
# 或要完整 runtime：
# find_package(thinking-kernel CONFIG REQUIRED)
# find_package(thinking-runtime CONFIG REQUIRED)

add_executable(kernel_app main.cpp)
target_link_libraries(kernel_app PRIVATE thinking::kernel)

add_executable(agent_app agent.cpp)
target_link_libraries(agent_app PRIVATE thinking::runtime)  # 需要 runtime 时
# C ABI 应用可另链 thinking::c
```

`thinking-runtime` 的配置会 `find_dependency(thinking-kernel <同版本> CONFIG)`、`Threads`、`CURL`、`SQLite3`，并检查 `QuickJS::qjs`/`qjs` 是否存在；`thinking-extensions` 安装后，runtime 配置导出：

```cmake
set(THINKING_BUILTINS_DIR "${PREFIX}/share/thinking/extensions")
set(THINKING_BUILTINS_MANIFEST "${THINKING_BUILTINS_DIR}/manifest.json")
```

宿主可把该目录复制进 app bundle 资源，并在运行时传入：

```cpp
thinking::HostOptions options;
options.sessionsRoot = "/var/lib/my_agent/sessions";
options.builtinsBundlePath = THINKING_BUILTINS_MANIFEST;  // 或 app bundle 内的 manifest 路径
options.clock = [] { return 1700000000000LL; };
auto host = thinking::Host::create(std::move(options));
```

C ABI 动态加载（Bun FFI / 任意语言）：

```c
#include "thinking/c_api.h"
/* thinking_host_new({"sessionsRoot":"...","builtinsBundlePath":"...","maxParallel":8}, &host, &err) */
/* thinking_host_submit(host, "{\"id\":1,\"cmd\":\"listSessions\"}", &out, &err) */
/* thinking_host_poll(host, 64, 0, &events, &err); thinking_host_free(host); */
```

`thinking_host_new` options JSON 支持：`sessionsRoot`、`extensionsDir`、`builtinsBundlePath`、`maxParallel`、`runtimeThreads`。所有返回的 `char*` 用 `thinking_free` 释放。共享库安装名使用 `@rpath`（macOS）/ SONAME（Linux），可随应用捆绑。C ABI 是给其他语言栈宿主准备的独立门面，不要求宿主 C++ 侧与其共享对象。

### 安装态冒烟

```sh
cmake --build build -j 8
(cd build && ctest -R consumption_smoke --output-on-failure)
```

该测试按组件安装到临时 prefix，校验三块制品产物（且确认 `thinking-runtime` 没有 `libqjs`），再以独立工程分别验证 `thinking-kernel`、`thinking-runtime`、C ABI 与宿主提供 QuickJS target 的 `find_package` 消费。

## 4. `FetchContent` 源码消费选项

`FetchContent_Declare(thinking SOURCE_DIR <repo>)` / `GIT_REPOSITORY ... GIT_TAG ...`，并在 `FetchContent_MakeAvailable(thinking)` 前提供 `QuickJS::qjs`/`qjs`。

被消费时的默认开关（`PROJECT_IS_TOP_LEVEL` 为假时）：

| 选项 | 被消费默认 | 说明 |
|---|---|---|
| `THINKING_BUILD_RUNTIME` | `ON` | 设 `OFF` 即只构建/暴露 `thinking::kernel`，不 require QuickJS/CURL/SQLite3/Bun |
| `THINKING_BUILD_C_API` | `ON` | 关闭后不构建 `thinking::c` 与 `c_api.h` |
| `THINKING_BUILD_CLI` | `OFF` | 不构建 `thinking_cli` |
| `THINKING_BUILD_TESTS` | `OFF` | 不注册测试 |
| `THINKING_BUILD_EXTENSIONS` | `OFF` | **消费方不运行 Bun**；需要内建扩展时注入预构建 `thinking-extensions` 资源 |
| `THINKING_BUILD_TUI` | `OFF` | 不构建 demo TUI/RTXUI |
| `THINKING_INSTALL` | `OFF` | 不注册 install/export 规则（由宿主负责打包） |
| `THINKING_QUICKJS_BOOTSTRAP` | `OFF` | 消费时禁止自动 FetchContent；必须宿主提供 `QuickJS::qjs`/`qjs` |
| `THINKING_QUICKJS_TARGET` | 空 | 显式指定宿主 QuickJS target 名 |
| `THINKING_EXTENSIONS_PREBUILT_DIR` | 空 | 指定预构建扩展目录（`manifest.json` + `*.js`）供安装/打包组件使用 |

顶层独立构建默认值：`THINKING_BUILD_RUNTIME=ON`、`THINKING_BUILD_C_API=ON`、`THINKING_BUILD_CLI/TESTS/EXTENSIONS/TUI/INSTALL=ON`、`THINKING_QUICKJS_BOOTSTRAP=ON`。

快速验证 FetchContent 模式（宿主提供 QuickJS，见 `tests/consumption_smoke/CMakeLists.txt`）：

```sh
cmake -S tests/consumption_smoke -B build-smoke-fc -G Ninja \
  -DCONSUMPTION_SMOKE_USE_FETCHCONTENT=ON \
  -DTHINKING_SOURCE_DIR=$PWD \
  -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake \
  -DCMAKE_PREFIX_PATH=<vcpkg_installed>/<triplet> \
  -DxxHash_DIR=<vcpkg_installed>/<triplet>/share/xxhash
cmake --build build-smoke-fc -j 8
./build-smoke-fc/consumption_smoke
```

## 5. 宿主注入项

库本身不持有模型密钥存储，不隐式选择系统目录；以下全部由宿主注入：

| 注入项 | 位置 | 说明 |
|---|---|---|
| 会话根目录 | `HostOptions.sessionsRoot`（C ABI `sessionsRoot`） | 每会话一个子目录（`header.json`、`commits-*.log`、`entries.log`/`tasks.log`/`tasks.json`/`misc.log`、`docs/{latest,history}/`、`journals/`、`base.json`、`snap-*.snap` checkpoint、`blobs/` 内容寻址大值）；宿主选择可写持久路径 |
| 扩展路径 | `HostOptions.extensionsDir`（单目录或 manifest.json）与 `HostOptions.builtinsBundlePath`（内建 manifest 或 bundle 路径） | 顶层开发构建可用编译期默认 manifest；正式宿主（尤其打包后）应显式传入 `thinking-extensions` 资源路径 |
| 模型凭据/授予面 | `HostOptions.grantedFiles`、`HostOptions.grantedStores`（`name -> path`）或环境变量 `THINKING_GRANTED_STORE=name=path`；OpenCode 常用 `OPENCODE_DB`、`OPENCODE_AUTH_STORE`、`OPENCODE_*_BASE`、`OPENCODE_API_KEY` | `granted.*` effect 仅允许授予的路径/存储（未授予 fail-closed）；库不管理密钥生命周期 |
| 时钟 | `HostOptions.clock`（C ABI 为 `clock` 数值固定时钟） | 测试注入固定/虚拟时钟保证确定性；生产用系统时钟 |
| 运行配置 | `HostOptions.maxParallel`、`runtimeThreads`、`platform`、`shell` | 并发上限、运行时线程数、宿主环境描述 |

## 6. 版本分层与迁移

| 层 | 版本/常量 | 说明 |
|---|---|---|
| 库 semver | `THINKING_VERSION` / CMake `project(VERSION 0.1.0)`（tag `v0.1.0`） | `thinking-kernel` 与 `thinking-runtime` 同版本同 release；`SameMinorVersion` 兼容策略（0.x minor 可能破坏兼容）；消费方建议钉精确 tag |
| QuickJS-ng | v0.18.0（宿主提供） | 宿主升级 QuickJS 时需同步验证 thinking；`thinking-extensions` 与 runtime/QuickJS 版本配套发布 |
| C ABI | `THINKING_C_ABI_VERSION = 1`（`thinking/c_api.h`、`thinking/version.h`） | `thinking_host_*` JSON 协议与结构布局按整数版本；升级只追加，破坏性变更 bump |
| 存储格式 | 当前单一格式（未发布阶段直接替换，不做旧格式迁移/兼容） | 不提供旧数据读取/迁移逻辑；未知格式字段 fail-closed；大值 blob-ref，checkpoint 回收旧日志 |
| 扩展/任务 | `name@MAJOR.MINOR.PATCH` | 会话 `agent.extensions` 记录生效版本；`registrySnapshot` 校验 sha256/version；缺失或不匹配 `extension_missing` / `definition_version_mismatch`，运行中任务钉旧版本，由任务 `upgrade`/迁移或失败处理 |
| 宿主协议 | `cmd`/`event` JSON 形状（`docs/spec/runtime.md` §4） | 命令/事件字段 append-only；视图/命令协议以 `docs/spec/` 为准 |

版本策略：项目尚未发布，存储/日志形状直接演进，不承诺旧目录兼容；扩展升级通过 `applyRegistry` 重建 registry，不要删除旧 bundle 直至在跑任务终态。
