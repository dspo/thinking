cmake_minimum_required(VERSION 3.24)

project(thinking VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

option(THINKING_BUILD_TESTS "Build tests" ${PROJECT_IS_TOP_LEVEL})
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(ThinkingStrictWarnings)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

find_package(xxHash CONFIG REQUIRED)
find_package(Threads REQUIRED)

option(THINKING_BUILD_CLI "Build thinking_cli" ${PROJECT_IS_TOP_LEVEL})
option(THINKING_BUILD_EXTENSIONS "Build TS extension bundles" ${PROJECT_IS_TOP_LEVEL})
option(THINKING_BUILD_TUI "Build TUI assets" ${PROJECT_IS_TOP_LEVEL})
set(THINKING_DEFAULT_BUILTINS_MANIFEST "")
if(THINKING_BUILD_EXTENSIONS)
    find_program(BUN_EXECUTABLE bun)
    if(BUN_EXECUTABLE)
        set(THINKING_DEFAULT_BUILTINS_MANIFEST
            "${CMAKE_CURRENT_SOURCE_DIR}/extensions/dist/manifest.json")
    endif()
endif()
set(THINKING_SANITIZERS "OFF" CACHE STRING "Sanitizer build: OFF|asan|ubsan|tsan")
if(THINKING_SANITIZERS STREQUAL "asan")
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
    add_compile_definitions(THINKING_SANITIZER=1)
elseif(THINKING_SANITIZERS STREQUAL "ubsan")
    add_compile_options(-fsanitize=undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=undefined)
    add_compile_definitions(THINKING_SANITIZER=1)
elseif(THINKING_SANITIZERS STREQUAL "tsan")
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
    add_compile_definitions(THINKING_SANITIZER=1)
endif()

# ---- kernel：durable log / fold / task / effect / recipe / view ----
add_library(thinking_kernel STATIC
    src/kernel/common/json.cpp
    src/kernel/common/hash.cpp
    src/kernel/common/ids.cpp
    src/kernel/common/io.cpp
    src/kernel/log/format.cpp
    src/kernel/log/lock.cpp
    src/kernel/log/reader.cpp
    src/kernel/log/writer.cpp
    src/kernel/commit/ops.cpp
    src/kernel/commit/builder.cpp
    src/kernel/commit/validate.cpp
    src/kernel/commit/fork.cpp
    src/kernel/task/transition.cpp
    src/kernel/task/apply.cpp
    src/kernel/task/scheduler.cpp
    src/kernel/task/ownership.cpp
    src/kernel/task/abort.cpp
    src/kernel/effect/journal.cpp
    src/kernel/recipe/recipe.cpp
    src/kernel/recipe/projection.cpp
    src/kernel/view/messages.cpp
    src/kernel/view/view.cpp
    src/kernel/view/pagination.cpp
    src/kernel/view/projection_parent_chain.cpp
    src/kernel/signal/signals.cpp
    src/kernel/signal/sha256.cpp
    src/kernel/signal/approval_key.cpp
    src/kernel/state/apply.cpp
    src/kernel/state/fold.cpp
    src/kernel/state/serialize.cpp
    src/kernel/common/chaos.cpp
    src/kernel/log/migrator.cpp
    src/kernel/log/snapshot.cpp
    src/kernel/log/open.cpp
)
add_library(thinking::kernel ALIAS thinking_kernel)
target_include_directories(thinking_kernel PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(thinking_kernel PUBLIC cxx_std_23)
target_link_libraries(thinking_kernel PUBLIC xxHash::xxhash)
thinking_enable_strict_warnings(thinking_kernel)
get_target_property(_thinking_kernel_link_deps thinking_kernel INTERFACE_LINK_LIBRARIES)
if("${_thinking_kernel_link_deps}" MATCHES "quickjs|QuickJS|libuv|simdjson|curl|sqlite")
    message(FATAL_ERROR "thinking_kernel must not depend on runtime libraries: ${_thinking_kernel_link_deps}")
endif()

# ---- QuickJS-ng（FetchContent，SYSTEM include 隔离第三方警告） ----
include(FetchContent)
set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_CLI_STATIC OFF CACHE BOOL "" FORCE)
set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(QJS_BUILD_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_Declare(quickjs_ng
    URL https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.18.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(quickjs_ng)

find_path(THINKING_SQLITE3_INCLUDE_DIR sqlite3.h)
find_library(THINKING_SQLITE3_LIBRARY sqlite3 REQUIRED)
find_package(CURL REQUIRED)
if(THINKING_SQLITE3_INCLUDE_DIR)
    # Ensure system SQLite headers are treated as SYSTEM for strict warning isolation.
    set(THINKING_SQLITE3_INCLUDE_DIRS ${THINKING_SQLITE3_INCLUDE_DIR})
endif()

# ---- runtime：Host/线程模型 + QuickJS 求值池 ----
add_library(thinking_runtime STATIC
    src/runtime/clock/clock.cpp
    src/runtime/host/queue.cpp
    src/runtime/host/command.cpp
    src/runtime/host/host.cpp
    src/runtime/host/commands_impl.cpp
    src/runtime/host/events.cpp
    src/runtime/host/execution.cpp
    src/runtime/js/context.cpp
    src/runtime/js/step.cpp
    src/runtime/js/pool.cpp
    src/runtime/js/modules/modules.cpp
    src/runtime/js/modules/runtime.cpp
    src/runtime/js/modules/net.cpp
    src/runtime/js/modules/crypto.cpp
    src/runtime/js/modules/granted.cpp
    src/runtime/js/modules/fs.cpp
    src/runtime/js/registry.cpp
    src/runtime/js/bundle.cpp
    src/runtime/js/loader.cpp
    src/runtime/js/sandbox/codemode.cpp
    src/runtime/mcp/mcp_manager.cpp
    src/runtime/effect/fence.cpp
    src/runtime/effect/fs_provider.cpp
    src/runtime/effect/process_provider.cpp
    src/runtime/effect/crypto_provider.cpp
    src/runtime/effect/granted_provider.cpp
    src/runtime/crypto/commoncrypto.cpp
    src/runtime/crypto/openssl.cpp
    src/runtime/net/curl_multi_loop.cpp
    src/runtime/effect/net_provider.cpp
    src/runtime/llm/sse_parser.cpp
    src/runtime/llm/event.cpp
    src/runtime/llm/transport.cpp
    src/runtime/llm/anthropic.cpp
    src/runtime/llm/stream.cpp
    src/runtime/llm/error_map.cpp
    src/runtime/llm/openai_completions.cpp
    src/runtime/llm/openai_responses.cpp
    src/export/markdown.cpp
    src/export/jsonl.cpp
)
add_library(thinking::runtime ALIAS thinking_runtime)
target_include_directories(thinking_runtime PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_features(thinking_runtime PUBLIC cxx_std_23)
target_link_libraries(thinking_runtime PUBLIC thinking_kernel
    PRIVATE $<BUILD_INTERFACE:qjs> $<INSTALL_INTERFACE:thinking_qjs>
            thinking_textfile CURL::libcurl ${THINKING_SQLITE3_LIBRARY}
            Threads::Threads)
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(thinking_runtime PRIVATE bcrypt ws2_32)
endif()
if(THINKING_SQLITE3_INCLUDE_DIR)
    target_include_directories(thinking_runtime SYSTEM PRIVATE ${THINKING_SQLITE3_INCLUDE_DIRS})
endif()
if(CURL_INCLUDE_DIRS)
    target_include_directories(thinking_runtime SYSTEM PRIVATE ${CURL_INCLUDE_DIRS})
endif()
target_include_directories(thinking_runtime SYSTEM PRIVATE ${quickjs_ng_SOURCE_DIR})
target_compile_definitions(thinking_runtime PRIVATE
    THINKING_PRELUDE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/js/prelude.js"
    THINKING_SANDBOX_PRELUDE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/js/sandbox/prelude.js")
if(THINKING_DEFAULT_BUILTINS_MANIFEST)
    target_compile_definitions(thinking_runtime PRIVATE
        THINKING_DEFAULT_BUILTINS_MANIFEST="${THINKING_DEFAULT_BUILTINS_MANIFEST}")
endif()
thinking_enable_strict_warnings(thinking_runtime)
set_target_properties(thinking_kernel thinking_runtime PROPERTIES
    POSITION_INDEPENDENT_CODE ON)

if(THINKING_DEFAULT_BUILTINS_MANIFEST)
    file(GLOB_RECURSE THINKING_EXTENSION_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/extensions/*/src/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/extensions/providers/opencode/*")
    add_custom_command(
        OUTPUT "${THINKING_DEFAULT_BUILTINS_MANIFEST}"
        COMMAND "${BUN_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/script/build-extensions.ts"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/script/build-extensions.ts"
            "${CMAKE_CURRENT_SOURCE_DIR}/script/engine-shims.ts"
            "${CMAKE_CURRENT_SOURCE_DIR}/extensions/builtin.json"
            ${THINKING_EXTENSION_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Building builtin extension bundles")
    add_custom_target(thinking_extensions ALL
        DEPENDS "${THINKING_DEFAULT_BUILTINS_MANIFEST}")
    add_dependencies(thinking_runtime thinking_extensions)
endif()

if(THINKING_BUILD_CLI)
    add_executable(thinking_cli cli/main.cpp)
    target_include_directories(thinking_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
                                              ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(thinking_cli PRIVATE cxx_std_23)
    target_link_libraries(thinking_cli PRIVATE thinking_runtime)
    thinking_enable_strict_warnings(thinking_cli)
endif()

# ---- RTXUI 生产 TUI（单进程 C++；依赖 RTXUI 仅随本仓构建启用） ----
if(THINKING_BUILD_TUI)
    set(RTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(RTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(RTXUI_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(RTXUI_BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
    set(RTXUI_BUILD_MODULE OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(rtxui
        URL https://github.com/ArthurSonzogni/RTXUI/archive/refs/tags/v0.1.5.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(rtxui)

    add_executable(thinking_tui
        src/demo/main.cpp
        src/demo/app.cpp
        src/demo/backend.cpp
        src/demo/instance_lock.cpp)
    target_include_directories(thinking_tui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(thinking_tui PRIVATE cxx_std_23)
    target_link_libraries(thinking_tui PRIVATE rtxui::rtxui thinking_runtime)
    if(TARGET thinking_extensions)
        add_dependencies(thinking_tui thinking_extensions)
    endif()
    thinking_enable_strict_warnings(thinking_tui)
endif()

add_library(thinking_c SHARED src/runtime/c_api/c_api.cpp)
add_library(thinking::c ALIAS thinking_c)
target_include_directories(thinking_c PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>)
target_compile_features(thinking_c PUBLIC cxx_std_23)
target_link_libraries(thinking_c PRIVATE thinking_runtime)
thinking_enable_strict_warnings(thinking_c)
set_target_properties(thinking_c PROPERTIES
    EXPORT_NAME c
    INSTALL_NAME_DIR "@rpath")

# ---- runtime/textfile：hashline 文本文件读写套件 ----
# 机制层：Tag 指纹、hashline patch 解析/应用、快照出处（seen 守卫 + stale Recovery）、
# 文件系统原语（fs_ops）与整文件原子替换（jsonl::WriteAtomic）。
add_library(thinking_textfile STATIC
    src/runtime/textfile/hashline.cpp
    src/runtime/textfile/hashline_apply.cpp
    src/runtime/textfile/snapshot_store.cpp
    src/runtime/textfile/edit_patch.cpp
    src/runtime/textfile/fs_ops.cpp
    src/runtime/textfile/jsonl.cpp
)
add_library(thinking::textfile ALIAS thinking_textfile)
target_include_directories(thinking_textfile PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>)
target_compile_features(thinking_textfile PUBLIC cxx_std_23)
target_link_libraries(thinking_textfile PRIVATE xxHash::xxhash)
thinking_enable_strict_warnings(thinking_textfile)
set_target_properties(thinking_textfile PROPERTIES POSITION_INDEPENDENT_CODE ON)
set_target_properties(thinking_kernel PROPERTIES EXPORT_NAME kernel)
set_target_properties(thinking_runtime PROPERTIES EXPORT_NAME runtime)
set_target_properties(thinking_textfile PROPERTIES EXPORT_NAME textfile)

# ---- 安装与 CMake 包导出（v0.1 消费面） ----
if(TARGET qjs)
    install(TARGETS qjs
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(TARGETS thinking_kernel thinking_textfile thinking_runtime thinking_c
    EXPORT thinkingTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
if(TARGET thinking_cli)
    install(TARGETS thinking_cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
install(DIRECTORY include/thinking DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(DIRECTORY src/kernel DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h")
if(THINKING_DEFAULT_BUILTINS_MANIFEST)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/extensions/dist/"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/thinking/extensions"
        FILES_MATCHING PATTERN "*.js" PATTERN "manifest.json")
endif()
set(THINKING_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/thinking")
install(EXPORT thinkingTargets
    FILE thinkingTargets.cmake
    NAMESPACE thinking::
    DESTINATION "${THINKING_CMAKE_INSTALL_DIR}")
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/thinkingConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/thinkingConfig.cmake"
    INSTALL_DESTINATION "${THINKING_CMAKE_INSTALL_DIR}")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/thinkingConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/thinkingConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/thinkingConfigVersion.cmake"
    DESTINATION "${THINKING_CMAKE_INSTALL_DIR}")

if(THINKING_BUILD_TESTS)
    enable_testing()

    add_executable(textfile_hashline_test tests/hashline_test.cpp)
    target_link_libraries(textfile_hashline_test PRIVATE thinking_textfile)
    target_compile_features(textfile_hashline_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(textfile_hashline_test)
    add_test(NAME textfile_hashline COMMAND textfile_hashline_test)

    add_executable(kernel_common_test tests/kernel_common_test.cpp)
    target_link_libraries(kernel_common_test PRIVATE thinking_kernel)
    target_compile_features(kernel_common_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_common_test)
    add_test(NAME kernel_common COMMAND kernel_common_test)

    add_executable(kernel_log_test tests/kernel_log_test.cpp)
    target_link_libraries(kernel_log_test PRIVATE thinking_kernel)
    target_compile_features(kernel_log_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_log_test)
    add_test(NAME kernel_log COMMAND kernel_log_test)

    add_executable(kernel_op_validate_test tests/kernel_op_validate_test.cpp)
    target_link_libraries(kernel_op_validate_test PRIVATE thinking_kernel)
    target_compile_features(kernel_op_validate_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_op_validate_test)
    add_test(NAME kernel_op_validate COMMAND kernel_op_validate_test)

    add_executable(kernel_fold_test tests/kernel_fold_test.cpp)
    target_link_libraries(kernel_fold_test PRIVATE thinking_kernel)
    target_compile_features(kernel_fold_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_fold_test)
    add_test(NAME kernel_fold COMMAND kernel_fold_test)

    add_executable(kernel_snapshot_test tests/kernel_snapshot_test.cpp)
    target_link_libraries(kernel_snapshot_test PRIVATE thinking_kernel)
    target_compile_features(kernel_snapshot_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_snapshot_test)
    add_test(NAME kernel_snapshot COMMAND kernel_snapshot_test)

    add_executable(kernel_migration_test tests/kernel_migration_test.cpp)
    target_link_libraries(kernel_migration_test PRIVATE thinking_kernel)
    target_compile_features(kernel_migration_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_migration_test)
    add_test(NAME kernel_migration COMMAND kernel_migration_test)

    add_executable(kernel_readonly_test tests/kernel_readonly_test.cpp)
    target_link_libraries(kernel_readonly_test PRIVATE thinking_kernel)
    target_compile_features(kernel_readonly_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_readonly_test)
    add_test(NAME kernel_readonly COMMAND kernel_readonly_test)

    add_executable(kernel_chaos_commit_test tests/kernel_chaos_commit_test.cpp)
    target_link_libraries(kernel_chaos_commit_test PRIVATE thinking_kernel)
    target_compile_features(kernel_chaos_commit_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_chaos_commit_test)
    add_test(NAME kernel_chaos_commit COMMAND kernel_chaos_commit_test)

    # Spec-name aliases (docs/spec/testing.md §4 S1) and kernel dependency guard.
    add_test(NAME log_write_test COMMAND kernel_log_test)
    add_test(NAME log_torn_test COMMAND kernel_log_test)
    add_test(NAME fold_test COMMAND kernel_fold_test)
    add_test(NAME snapshot_test COMMAND kernel_snapshot_test)
    add_test(NAME readonly_test COMMAND kernel_readonly_test)
    add_test(NAME migration_test COMMAND kernel_migration_test)
    add_test(NAME chaos_commit_test COMMAND kernel_chaos_commit_test)
    add_executable(kernel_task_transition_test tests/kernel_task_transition_test.cpp)
    target_link_libraries(kernel_task_transition_test PRIVATE thinking_kernel)
    target_compile_features(kernel_task_transition_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_task_transition_test)
    add_test(NAME kernel_task_transition COMMAND kernel_task_transition_test)

    add_executable(kernel_step_apply_test tests/kernel_step_apply_test.cpp)
    target_link_libraries(kernel_step_apply_test PRIVATE thinking_kernel)
    target_compile_features(kernel_step_apply_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_step_apply_test)
    add_test(NAME kernel_step_apply COMMAND kernel_step_apply_test)

    add_executable(kernel_scheduler_test tests/kernel_scheduler_test.cpp)
    target_link_libraries(kernel_scheduler_test PRIVATE thinking_kernel)
    target_compile_features(kernel_scheduler_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_scheduler_test)
    add_test(NAME kernel_scheduler COMMAND kernel_scheduler_test)

    add_executable(kernel_ownership_test tests/kernel_ownership_test.cpp)
    target_link_libraries(kernel_ownership_test PRIVATE thinking_kernel)
    target_compile_features(kernel_ownership_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_ownership_test)
    add_test(NAME kernel_ownership COMMAND kernel_ownership_test)

    add_executable(kernel_effect_test tests/kernel_effect_test.cpp)
    target_link_libraries(kernel_effect_test PRIVATE thinking_kernel)
    target_compile_features(kernel_effect_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_effect_test)
    add_test(NAME kernel_effect COMMAND kernel_effect_test)

    add_executable(kernel_signal_test tests/kernel_signal_test.cpp)
    target_link_libraries(kernel_signal_test PRIVATE thinking_kernel)
    target_compile_features(kernel_signal_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_signal_test)
    add_test(NAME kernel_signal COMMAND kernel_signal_test)

    add_executable(kernel_projection_test tests/kernel_projection_test.cpp)
    target_link_libraries(kernel_projection_test PRIVATE thinking_kernel)
    target_compile_features(kernel_projection_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_projection_test)
    add_test(NAME kernel_projection COMMAND kernel_projection_test)

    add_executable(kernel_view_test tests/kernel_view_test.cpp)
    target_link_libraries(kernel_view_test PRIVATE thinking_kernel)
    target_compile_features(kernel_view_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_view_test)
    add_test(NAME kernel_view COMMAND kernel_view_test)

    add_executable(kernel_property_test tests/kernel_property_test.cpp
                                     tests/support/fake_executor.cpp)
    target_include_directories(kernel_property_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(kernel_property_test PRIVATE thinking_kernel)
    target_compile_features(kernel_property_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_property_test)
    add_test(NAME kernel_property COMMAND kernel_property_test)

    add_executable(kernel_chaos_test tests/kernel_chaos_test.cpp
                                  tests/support/fake_executor.cpp)
    target_include_directories(kernel_chaos_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(kernel_chaos_test PRIVATE thinking_kernel)
    target_compile_features(kernel_chaos_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_chaos_test)
    add_test(NAME kernel_chaos COMMAND kernel_chaos_test)

    add_executable(kernel_truth_test tests/kernel_truth_test.cpp)
    target_link_libraries(kernel_truth_test PRIVATE thinking_kernel)
    target_compile_features(kernel_truth_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(kernel_truth_test)
    add_test(NAME kernel_truth COMMAND kernel_truth_test)

    # Spec-name aliases (docs/spec/testing.md §4 S2).
    add_test(NAME task_machine_test COMMAND kernel_task_transition_test)
    add_test(NAME step_apply_test COMMAND kernel_step_apply_test)
    add_test(NAME scheduler_test COMMAND kernel_scheduler_test)
    add_test(NAME ownership_test COMMAND kernel_ownership_test)
    add_test(NAME effect_test COMMAND kernel_effect_test)
    add_test(NAME signal_test COMMAND kernel_signal_test)
    add_test(NAME recipe_test COMMAND kernel_projection_test)
    add_test(NAME view_test COMMAND kernel_view_test)
    add_executable(runtime_host_test tests/runtime_host_test.cpp)
    target_link_libraries(runtime_host_test PRIVATE thinking_runtime)
    target_compile_features(runtime_host_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_host_test)
    add_test(NAME runtime_host COMMAND runtime_host_test)

    add_executable(runtime_js_test tests/runtime_js_test.cpp)
    target_link_libraries(runtime_js_test PRIVATE thinking_runtime)
    target_include_directories(runtime_js_test SYSTEM PRIVATE ${quickjs_ng_SOURCE_DIR})
    target_compile_features(runtime_js_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_js_test)
    add_test(NAME runtime_js COMMAND runtime_js_test)

    add_executable(runtime_engine_modules_test tests/runtime_engine_modules_test.cpp)
    target_link_libraries(runtime_engine_modules_test PRIVATE thinking_runtime)
    target_include_directories(runtime_engine_modules_test SYSTEM PRIVATE ${quickjs_ng_SOURCE_DIR})
    target_compile_features(runtime_engine_modules_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_engine_modules_test)
    add_test(NAME runtime_engine_modules COMMAND runtime_engine_modules_test)

    add_executable(runtime_fs_provider_test tests/runtime_fs_provider_test.cpp)
    target_link_libraries(runtime_fs_provider_test PRIVATE thinking_runtime thinking_textfile)
    target_compile_features(runtime_fs_provider_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_fs_provider_test)
    add_test(NAME runtime_fs_provider COMMAND runtime_fs_provider_test)

    add_executable(runtime_fence_test tests/runtime_fence_test.cpp)
    target_link_libraries(runtime_fence_test PRIVATE thinking_runtime thinking_textfile)
    target_compile_features(runtime_fence_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_fence_test)
    add_test(NAME runtime_fence COMMAND runtime_fence_test)

    add_executable(runtime_crypto_test tests/runtime_crypto_test.cpp)
    target_link_libraries(runtime_crypto_test PRIVATE thinking_runtime)
    target_compile_features(runtime_crypto_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_crypto_test)
    add_test(NAME runtime_crypto COMMAND runtime_crypto_test)

    add_executable(runtime_granted_test tests/runtime_granted_test.cpp)
    target_link_libraries(runtime_granted_test PRIVATE thinking_runtime ${THINKING_SQLITE3_LIBRARY})
    if(THINKING_SQLITE3_INCLUDE_DIR)
        target_include_directories(runtime_granted_test SYSTEM PRIVATE ${THINKING_SQLITE3_INCLUDE_DIRS})
    endif()
    target_compile_features(runtime_granted_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_granted_test)
    add_test(NAME runtime_granted COMMAND runtime_granted_test)

    add_executable(runtime_process_test tests/runtime_process_test.cpp)
    target_link_libraries(runtime_process_test PRIVATE thinking_runtime)
    target_compile_features(runtime_process_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_process_test)
    add_test(NAME runtime_process COMMAND runtime_process_test)

    add_executable(runtime_net_test tests/runtime_net_test.cpp)
    target_link_libraries(runtime_net_test PRIVATE thinking_runtime)
    target_compile_features(runtime_net_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_net_test)
    add_test(NAME runtime_net COMMAND runtime_net_test)

    add_executable(runtime_llm_core_test tests/runtime_llm_core_test.cpp)
    target_link_libraries(runtime_llm_core_test PRIVATE thinking_runtime)
    target_compile_features(runtime_llm_core_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_llm_core_test)
    add_test(NAME runtime_llm_core COMMAND runtime_llm_core_test)

    add_executable(runtime_llm_openai_test tests/runtime_llm_openai_test.cpp)
    target_link_libraries(runtime_llm_openai_test PRIVATE thinking_runtime)
    target_compile_features(runtime_llm_openai_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_llm_openai_test)
    add_test(NAME runtime_llm_openai COMMAND runtime_llm_openai_test)

    add_executable(runtime_capi_test tests/runtime_capi_test.cpp)
    target_link_libraries(runtime_capi_test PRIVATE thinking_c)
    target_compile_features(runtime_capi_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_capi_test)
    add_test(NAME runtime_capi COMMAND runtime_capi_test)

    add_executable(runtime_registry_test tests/runtime_registry_test.cpp)
    target_link_libraries(runtime_registry_test PRIVATE thinking_runtime)
    target_compile_features(runtime_registry_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_registry_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_registry_test thinking_extensions)
    endif()
    add_test(NAME runtime_registry COMMAND runtime_registry_test)

    add_executable(runtime_generation_basic_test tests/runtime_generation_basic_test.cpp)
    target_link_libraries(runtime_generation_basic_test PRIVATE thinking_runtime)
    target_compile_features(runtime_generation_basic_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_generation_basic_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_generation_basic_test thinking_extensions)
    endif()
    add_test(NAME runtime_generation_basic COMMAND runtime_generation_basic_test)

    add_executable(runtime_approvals_test tests/runtime_approvals_test.cpp)
    target_link_libraries(runtime_approvals_test PRIVATE thinking_runtime)
    target_compile_features(runtime_approvals_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_approvals_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_approvals_test thinking_extensions)
    endif()
    add_test(NAME runtime_approvals COMMAND runtime_approvals_test)

    add_executable(runtime_inbox_test tests/runtime_inbox_test.cpp)
    target_link_libraries(runtime_inbox_test PRIVATE thinking_runtime)
    target_compile_features(runtime_inbox_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_inbox_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_inbox_test thinking_extensions)
    endif()
    add_test(NAME runtime_inbox COMMAND runtime_inbox_test)

    add_executable(runtime_coding_test tests/runtime_coding_test.cpp)
    target_link_libraries(runtime_coding_test PRIVATE thinking_runtime thinking_textfile)
    target_compile_features(runtime_coding_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_coding_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_coding_test thinking_extensions)
    endif()
    add_test(NAME runtime_coding COMMAND runtime_coding_test)

    add_executable(runtime_compaction_test tests/runtime_compaction_test.cpp)
    target_link_libraries(runtime_compaction_test PRIVATE thinking_runtime)
    target_compile_features(runtime_compaction_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_compaction_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_compaction_test thinking_extensions)
    endif()
    add_test(NAME runtime_compaction COMMAND runtime_compaction_test)

    add_executable(runtime_prompt_test tests/runtime_prompt_test.cpp)
    target_link_libraries(runtime_prompt_test PRIVATE thinking_runtime)
    target_compile_features(runtime_prompt_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_prompt_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_prompt_test thinking_extensions)
    endif()
    add_test(NAME runtime_prompt COMMAND runtime_prompt_test)

    add_executable(runtime_reminders_test tests/runtime_reminders_test.cpp)
    target_link_libraries(runtime_reminders_test PRIVATE thinking_runtime)
    target_compile_features(runtime_reminders_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_reminders_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_reminders_test thinking_extensions)
    endif()
    add_test(NAME runtime_reminders COMMAND runtime_reminders_test)

    add_executable(runtime_resilience_test tests/runtime_resilience_test.cpp)
    target_link_libraries(runtime_resilience_test PRIVATE thinking_runtime)
    target_compile_features(runtime_resilience_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_resilience_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_resilience_test thinking_extensions)
    endif()
    add_test(NAME runtime_resilience COMMAND runtime_resilience_test)

    add_executable(runtime_recipe_bytes_test tests/runtime_recipe_bytes_test.cpp)
    target_link_libraries(runtime_recipe_bytes_test PRIVATE thinking_runtime)
    target_compile_features(runtime_recipe_bytes_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_recipe_bytes_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_recipe_bytes_test thinking_extensions)
    endif()
    add_test(NAME runtime_recipe_bytes COMMAND runtime_recipe_bytes_test)

    add_executable(runtime_subagent_test tests/runtime_subagent_test.cpp)
    target_link_libraries(runtime_subagent_test PRIVATE thinking_runtime)
    target_compile_features(runtime_subagent_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_subagent_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_subagent_test thinking_extensions)
    endif()
    add_test(NAME runtime_subagent COMMAND runtime_subagent_test)

    add_executable(runtime_opencode_integration_test tests/runtime_opencode_integration_test.cpp)
    target_link_libraries(runtime_opencode_integration_test PRIVATE thinking_runtime ${THINKING_SQLITE3_LIBRARY})
    if(THINKING_SQLITE3_INCLUDE_DIR)
        target_include_directories(runtime_opencode_integration_test SYSTEM PRIVATE ${THINKING_SQLITE3_INCLUDE_DIRS})
    endif()
    target_compile_features(runtime_opencode_integration_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_opencode_integration_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_opencode_integration_test thinking_extensions)
    endif()
    add_test(NAME runtime_opencode_integration COMMAND runtime_opencode_integration_test)

    add_executable(runtime_misc_test tests/runtime_misc_test.cpp)
    target_link_libraries(runtime_misc_test PRIVATE thinking_runtime)
    target_compile_features(runtime_misc_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_misc_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_misc_test thinking_extensions)
    endif()
    add_test(NAME runtime_misc COMMAND runtime_misc_test)

    add_executable(e2e_agent_test tests/e2e/e2e_agent_test.cpp)
    target_link_libraries(e2e_agent_test PRIVATE thinking_runtime)
    target_compile_features(e2e_agent_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(e2e_agent_test)
    if(TARGET thinking_extensions)
        add_dependencies(e2e_agent_test thinking_extensions)
    endif()
    add_test(NAME e2e_agent COMMAND e2e_agent_test)

    add_executable(chaos_restart_test tests/e2e/chaos_restart_test.cpp)
    target_link_libraries(chaos_restart_test PRIVATE thinking_runtime)
    target_compile_features(chaos_restart_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(chaos_restart_test)
    if(TARGET thinking_extensions)
        add_dependencies(chaos_restart_test thinking_extensions)
    endif()
    add_test(NAME chaos_restart COMMAND chaos_restart_test)

    add_executable(runtime_mcp_test tests/runtime_mcp_test.cpp)
    target_link_libraries(runtime_mcp_test PRIVATE thinking_runtime)
    target_compile_features(runtime_mcp_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_mcp_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_mcp_test thinking_extensions)
    endif()
    add_test(NAME runtime_mcp COMMAND runtime_mcp_test)

    add_executable(runtime_codemode_test tests/runtime_codemode_test.cpp)
    target_link_libraries(runtime_codemode_test PRIVATE thinking_runtime)
    target_compile_features(runtime_codemode_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_codemode_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_codemode_test thinking_extensions)
    endif()
    add_test(NAME runtime_codemode COMMAND runtime_codemode_test)

    add_executable(runtime_spill_test tests/runtime_spill_test.cpp)
    target_link_libraries(runtime_spill_test PRIVATE thinking_runtime)
    target_compile_features(runtime_spill_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_spill_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_spill_test thinking_extensions)
    endif()
    add_test(NAME runtime_spill COMMAND runtime_spill_test)

    add_executable(runtime_commands_test tests/runtime_commands_test.cpp)
    target_link_libraries(runtime_commands_test PRIVATE thinking_runtime)
    target_compile_features(runtime_commands_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_commands_test)
    add_test(NAME runtime_commands COMMAND runtime_commands_test)

    if(THINKING_BUILD_CLI)
        add_test(NAME cli_test
            COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_test.py
                    $<TARGET_FILE:thinking_cli>)
    endif()

    if(THINKING_BUILD_TUI)
        add_executable(tui_prototype_test
            tests/tui_prototype_test.cpp
            src/demo/app.cpp
            src/demo/backend.cpp
            src/demo/instance_lock.cpp)
        target_include_directories(tui_prototype_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_features(tui_prototype_test PRIVATE cxx_std_23)
        target_link_libraries(tui_prototype_test PRIVATE rtxui::rtxui thinking_runtime)
        if(TARGET thinking_extensions)
            add_dependencies(tui_prototype_test thinking_extensions)
        endif()
        thinking_enable_strict_warnings(tui_prototype_test)
        add_test(NAME tui_prototype COMMAND tui_prototype_test)

        add_executable(tui_host_test
            tests/tui_host_test.cpp
            src/demo/app.cpp
            src/demo/backend.cpp
            src/demo/instance_lock.cpp)
        target_include_directories(tui_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_features(tui_host_test PRIVATE cxx_std_23)
        target_link_libraries(tui_host_test PRIVATE rtxui::rtxui thinking_runtime)
        if(TARGET thinking_extensions)
            add_dependencies(tui_host_test thinking_extensions)
        endif()
        thinking_enable_strict_warnings(tui_host_test)
        add_test(NAME tui_host COMMAND tui_host_test)
    endif()

    add_executable(runtime_export_test tests/runtime_export_test.cpp)
    target_link_libraries(runtime_export_test PRIVATE thinking_runtime)
    target_compile_features(runtime_export_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_export_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_export_test thinking_extensions)
    endif()
    add_test(NAME runtime_export COMMAND runtime_export_test)

    add_executable(runtime_fork_test tests/runtime_fork_test.cpp)
    target_link_libraries(runtime_fork_test PRIVATE thinking_runtime)
    target_compile_features(runtime_fork_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_fork_test)
    if(TARGET thinking_extensions)
        add_dependencies(runtime_fork_test thinking_extensions)
    endif()
    add_test(NAME runtime_fork COMMAND runtime_fork_test)

    add_executable(runtime_view_properties_test tests/runtime_view_properties_test.cpp)
    target_link_libraries(runtime_view_properties_test PRIVATE thinking_runtime)
    target_compile_features(runtime_view_properties_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_view_properties_test)
    add_test(NAME runtime_view_properties COMMAND runtime_view_properties_test)

    add_executable(runtime_chaos_test tests/runtime_chaos_test.cpp)
    target_link_libraries(runtime_chaos_test PRIVATE thinking_runtime)
    target_compile_features(runtime_chaos_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_chaos_test)
    add_test(NAME runtime_chaos COMMAND runtime_chaos_test)

    add_executable(runtime_determinism_test tests/runtime_determinism_test.cpp)
    target_link_libraries(runtime_determinism_test PRIVATE thinking_runtime)
    target_compile_features(runtime_determinism_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_determinism_test)
    add_test(NAME runtime_determinism COMMAND runtime_determinism_test)

    add_executable(runtime_js_isolation_test tests/runtime_js_isolation_test.cpp)
    target_link_libraries(runtime_js_isolation_test PRIVATE thinking_runtime)
    target_compile_features(runtime_js_isolation_test PRIVATE cxx_std_23)
    thinking_enable_strict_warnings(runtime_js_isolation_test)
    add_test(NAME runtime_js_isolation COMMAND runtime_js_isolation_test)

    if(THINKING_SANITIZERS STREQUAL "OFF" AND TARGET thinking_cli)
        add_test(NAME consumption_smoke
            COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/consumption_smoke/run_smoke.py
                    ${CMAKE_BINARY_DIR}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/consumption_smoke
                    ${CMAKE_CURRENT_BINARY_DIR}/consumption_smoke_work)
    endif()
    add_test(NAME kernel_link_check
        COMMAND ${CMAKE_COMMAND} "-DDEPS=${_thinking_kernel_link_deps}" -P
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/kernel_link_check.cmake)
endif()
