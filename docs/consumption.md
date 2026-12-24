# Thinking 库消费指南（v0.1.0）

本仓提供可嵌入的 durable agent kernel / runtime（C++23 静态库）、单进程 C ABI 共享库、内建扩展 bundle 与 CLI 示例（仓库内 TUI 为 C++23 + RTXUI，不随库安装）。生产集成推荐通过 CMake 包消费；也可 `FetchContent` 源码引入或直接加载 `libthinking_c`。

## 1. 安装（`cmake --install`）

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
cmake --build build -j 8
cmake --install build --prefix /opt/thinking
```

安装树（`<prefix>`）：

| 路径 | 内容 |
|---|---|
| `include/thinking/{version,host,session,export,c_api}.h` | 公开头：版本常量、Host JSON 命令面、fork/导出、C ABI |
| `include/kernel/.../*.h` | 公开头依赖的内核类型/常量头（与 `thinking::kernel` 兼容） |
| `lib/libthinking_kernel.a`、`libthinking_runtime.a`、`libthinking_textfile.a` | 静态库（目标 `thinking::kernel` / `thinking::runtime` / 内部 `thinking::textfile`） |
| `lib/libthinking_c.{dylib,so}`（Windows `bin/thinking_c.dll`） | C ABI 共享库（目标 `thinking::c`） |
| `lib/libqjs.a` | 私有 QuickJS 静态实现细节（由 `thinking::runtime` 自动链接，不需要宿主显式引用） |
| `share/thinking/extensions/{manifest.json,*.js}` | 内建扩展 bundle；`THINKING_BUILTINS_MANIFEST` 变量指向其 `manifest.json`（另有 `THINKING_BUILTINS_DIR`） |
| `lib/cmake/thinking/{thinkingConfig,thinkingConfigVersion,thinkingTargets}.cmake` | CMake 包配置 |
| `bin/thinking_cli` | CLI（若 `THINKING_BUILD_CLI=ON`，顶层构建默认 ON） |

第三方依赖（xxHash、libcurl、SQLite3、QuickJS）均以 PRIVATE 方式链接进项目目标（静态库链接依赖由包配置处理/提供私有导入目标），不会向宿主导出可冲突的第三方 CMake 目标。`find_package(xxHash)` 与系统 libcurl/SQLite3 需在构建环境中可发现（vcpkg manifest 提供 xxHash；未提供 xxHash CMake 包时配置会回落查找 `libxxhash`）。

## 2. `find_package(thinking CONFIG)` 消费

独立工程 `CMakeLists.txt`（完整示例见 `tests/consumption_smoke/`）：

```cmake
cmake_minimum_required(VERSION 3.24)
project(my_agent LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(thinking 0.1 CONFIG REQUIRED)

add_executable(my_agent main.cpp)
target_link_libraries(my_agent PRIVATE thinking::runtime)
# 需要 C ABI 时：target_link_libraries(capi_app PRIVATE thinking::c)
# 只需要日志/折叠/视图内核时：target_link_libraries(kernel_app PRIVATE thinking::kernel)
```

```sh
cmake -S my_agent -B build-my -G Ninja \
  -DCMAKE_PREFIX_PATH=/opt/thinking \
  -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
cmake --build build-my -j 8
./build-my/my_agent
```

最小 Host 用法：

```cpp
#include "thinking/host.h"
#include "thinking/version.h"

thinking::HostOptions options;
options.sessionsRoot = "/var/lib/my_agent/sessions";
options.clock = [] { return 1700000000000LL; };
options.builtinsBundlePath = THINKING_BUILTINS_MANIFEST; // CMake 配置导出的路径
auto host = thinking::Host::create(std::move(options));
thinking::CommandEnvelope cmd{1, "listSessions", thinking::kernel::Json::object()};
auto listed = (*host)->submit(cmd);
```

（头文件不引入 CMake 宏时，可在 CMake 中 `target_compile_definitions(my_agent PRIVATE THINKING_SMOKE_BUILTINS="${THINKING_BUILTINS_MANIFEST}")`，或直接从环境/配置传入路径。）

C ABI 动态加载（Bun FFI / 任意语言）：

```c
#include "thinking/c_api.h"
/* thinking_host_new({"sessionsRoot":"...","builtinsBundlePath":"...","maxParallel":8}, &host, &err) */
/* thinking_host_submit(host, "{\"id\":1,\"cmd\":\"listSessions\"}", &out, &err) */
/* thinking_host_poll(host, 64, 0, &events, &err); thinking_host_free(host); */
```

`thinking_host_new` options JSON 支持：`sessionsRoot`、`extensionsDir`、`builtinsBundlePath`、`maxParallel`、`runtimeThreads`。所有返回的 `char*` 用 `thinking_free` 释放。共享库安装名使用 `@rpath`（macOS）/ SONAME（Linux），可随应用捆绑。

### 安装态冒烟

```sh
cmake --build build -j 8
(cd build && ctest -R consumption_smoke --output-on-failure)
```

该测试执行 `cmake --install build --prefix <tmp>`，校验产物清单，再以独立工程 `find_package(thinking CONFIG)` 构建并运行 `consumption_smoke`（C++ Host `listSessions`）与 `consumption_capi_smoke`（C ABI 动态库 `listSessions`）。

## 3. `FetchContent` 源码消费

```cmake
include(FetchContent)
FetchContent_Declare(thinking
  GIT_REPOSITORY <repo-url> GIT_TAG v0.1.0) # 或 SOURCE_DIR <本地 checkout>
FetchContent_MakeAvailable(thinking)
target_link_libraries(my_agent PRIVATE thinking::runtime)
```

被消费时四个构建开关默认 OFF（仅声明为 `option(... ${PROJECT_IS_TOP_LEVEL})`）：

- `THINKING_BUILD_CLI=OFF`（不构建 `thinking_cli`）
- `THINKING_BUILD_TESTS=OFF`（不构建/注册测试）
- `THINKING_BUILD_EXTENSIONS=OFF`（不运行 Bun/esbuild 生成内建 bundle；无默认 manifest，需由宿主提供 `builtinsBundlePath/extensionsDir`）
- `THINKING_BUILD_TUI=OFF`（不构建 TUI 资产）

快速验证 FetchContent 模式（不污染主仓构建目录）：

```sh
cmake -S tests/consumption_smoke -B build-smoke-fc -G Ninja \
  -DCONSUMPTION_SMOKE_USE_FETCHCONTENT=ON \
  -DTHINKING_SOURCE_DIR=$PWD \
  -DxxHash_DIR=<vcpkg_installed>/<triplet>/share/xxhash \
  -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
cmake --build build-smoke-fc -j 8 && ./build-smoke-fc/consumption_smoke
```

依赖复用策略：CMake 先 `find_package`/`find_library` 发现运行库依赖（xxHash、libcurl、SQLite3）；QuickJS 固定 FetchContent `quickjs-ng v0.18.0`（无稳定系统 CMake 包，可预置 `FETCHCONTENT_SOURCE_DIR_QUICKJS_NG` 离线镜像）。第三方目标不进入导出接口可见性（`PRIVATE` 链接，导出包只暴露 `thinking::kernel/runtime/c` 与内部 `thinking::textfile`；QuickJS 通过包配置中的私有导入库提供）。若宿主已定义 `xxHash::xxhash`/`CURL::libcurl`，配置会复用宿主 target，避免重复版本污染。

## 4. 宿主注入项

库本身不持有模型密钥存储，不隐式选择系统目录；以下全部由宿主注入：

| 注入项 | 位置 | 说明 |
|---|---|---|
| 会话根目录 | `HostOptions.sessionsRoot`（`createSession`/`listSessions` 的基础；C ABI `sessionsRoot`） | 每会话一个子目录（`header.json`、`log-*.seg`、可选快照）。必须由宿主选择可写持久路径。 |
| 扩展搜索路径 | `HostOptions.extensionsDir`（单目录或 manifest.json）与 `HostOptions.builtinsBundlePath`（内建 manifest 或 bundle 路径） | 默认空时使用编译期内建 manifest（仅顶层构建/安装树）；`FetchContent` 消费无默认 bundle，由宿主显式注入。 |
| 模型凭据/授予面 | `HostOptions.grantedFiles`、`HostOptions.grantedStores`（`name -> path`）或环境变量 `THINKING_GRANTED_STORE=name=path`；OpenCode 常用 `OPENCODE_DB`、`OPENCODE_AUTH_STORE`、`OPENCODE_*_BASE`、`OPENCODE_API_KEY` | `granted.*` effect 仅允许授予的路径/存储（未授予 fail-closed）；库不管理密钥生命周期。 |
| 时钟 | `HostOptions.clock`（返回 epoch ms 的可调用对象；C ABI 为 `clock` 数值固定时钟） | 测试注入固定/虚拟时钟保证确定性；生产用系统时钟。 |
| 运行配置 | `HostOptions.maxParallel`、`runtimeThreads`、`platform`、`shell` | 并发上限、运行时线程数、宿主环境描述。 |

## 5. 版本分层与迁移

| 层 | 版本/常量 | 说明 |
|---|---|---|
| 库 semver | `THINKING_VERSION` / CMake `project(VERSION 0.1.0)`（tag `v0.1.0`） | `thinkingConfigVersion.cmake` 采用 `SameMinorVersion` 兼容策略（0.x minor 可能破坏兼容）；消费方建议钉精确 tag。 |
| C ABI | `THINKING_C_ABI_VERSION = 1`（`thinking/c_api.h`、`thinking/version.h`） | `thinking_host_*` JSON 协议与结构布局按整数版本；升级只追加，破坏性变更 bump。 |
| 日志格式 | `THINKING_LOG_FORMAT_VERSION = 1`（`header.json.format`） | 打开旧 fixture 通过 `MigratorRegistry` 链在内存升级（只读打开不写盘）；未知版本 fail-closed；可写打开迁移后写新快照。 |
| 扩展/任务 | `name@MAJOR.MINOR.PATCH` | 会话 `agent.extensions` 记录生效版本；`registrySnapshot` 校验 sha256/version；缺失或不匹配 `extension_missing` / `definition_version_mismatch`，运行中任务钉旧版本，由任务 `upgrade`/迁移或失败处理。 |
| 宿主协议 | `cmd`/`event` JSON 形状（`docs/spec/runtime.md` §4） | 命令/事件字段 append-only；视图/命令协议以 `docs/spec/` 为准。 |

升级建议：保留旧日志目录，先用只读打开校验（迁移只作用于内存），再以可写打开落新快照；扩展升级通过 `applyRegistry` 重建 registry，不要删除旧 bundle 直至在跑任务终态。
