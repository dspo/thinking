cmake_minimum_required(VERSION 3.24)
project(consumption_smoke LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 两种消费方式：
# - 默认 find_package(thinking-kernel / thinking-runtime CONFIG)（安装态）；
# - -DCONSUMPTION_SMOKE_USE_FETCHCONTENT=ON + -DTHINKING_SOURCE_DIR=... 用于 FetchContent 冒烟。
# 两种方式都要求宿主先提供 QuickJS-ng（Steer 场景由宿主根工程提供同一份目标）。
option(CONSUMPTION_SMOKE_USE_FETCHCONTENT "Consume thinking via FetchContent" OFF)
if(CONSUMPTION_SMOKE_USE_FETCHCONTENT)
    include(FetchContent)
    if(NOT DEFINED THINKING_SOURCE_DIR)
        message(FATAL_ERROR "FetchContent smoke requires -DTHINKING_SOURCE_DIR=<repo>")
    endif()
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

    set(_thinking_saved_build_cli ${THINKING_BUILD_CLI})
    set(_thinking_saved_build_tests ${THINKING_BUILD_TESTS})
    set(_thinking_saved_build_ext ${THINKING_BUILD_EXTENSIONS})
    set(_thinking_saved_build_tui ${THINKING_BUILD_TUI})
    FetchContent_Declare(thinking SOURCE_DIR "${THINKING_SOURCE_DIR}")
    FetchContent_MakeAvailable(thinking)
    if(THINKING_BUILD_CLI OR THINKING_BUILD_TESTS OR THINKING_BUILD_EXTENSIONS OR THINKING_BUILD_TUI)
        message(FATAL_ERROR "consumed thinking options must default OFF")
    endif()
    if(NOT TARGET thinking_runtime)
        message(FATAL_ERROR "consumed thinking runtime target missing")
    endif()
    set(THINKING_BUILTINS_DIR "")
    set(THINKING_BUILTINS_MANIFEST "")
else()
    if(NOT TARGET QuickJS::qjs)
        if(DEFINED THINKING_SMOKE_QUICKJS_LIBRARY AND DEFINED THINKING_SMOKE_QUICKJS_INCLUDE_DIR)
            add_library(QuickJS::qjs UNKNOWN IMPORTED)
            set_target_properties(QuickJS::qjs PROPERTIES
                IMPORTED_LOCATION "${THINKING_SMOKE_QUICKJS_LIBRARY}"
                INTERFACE_INCLUDE_DIRECTORIES "${THINKING_SMOKE_QUICKJS_INCLUDE_DIR}"
                INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${THINKING_SMOKE_QUICKJS_INCLUDE_DIR}")
        else()
            find_package(QuickJS CONFIG REQUIRED)
        endif()
    endif()
    find_package(thinking-kernel CONFIG REQUIRED)
    find_package(thinking-runtime CONFIG REQUIRED)
endif()

add_executable(consumption_smoke main.cpp)
target_link_libraries(consumption_smoke PRIVATE thinking::runtime)
if(THINKING_BUILTINS_MANIFEST)
    target_compile_definitions(consumption_smoke PRIVATE
        THINKING_SMOKE_BUILTINS="${THINKING_BUILTINS_MANIFEST}")
endif()

add_executable(consumption_kernel_smoke kernel_smoke.cpp)
target_link_libraries(consumption_kernel_smoke PRIVATE thinking::kernel)

if(TARGET thinking::c)
    add_executable(consumption_capi_smoke capi_smoke.cpp)
    target_link_libraries(consumption_capi_smoke PRIVATE thinking::c)
endif()
