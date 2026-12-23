cmake_minimum_required(VERSION 3.24)
project(consumption_smoke LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 两种消费方式：默认 find_package(thinking CONFIG)（安装态）；
# -DCONSUMPTION_SMOKE_USE_FETCHCONTENT=ON + -DTHINKING_SOURCE_DIR=... 用于 FetchContent 冒烟。
option(CONSUMPTION_SMOKE_USE_FETCHCONTENT "Consume thinking via FetchContent" OFF)
if(CONSUMPTION_SMOKE_USE_FETCHCONTENT)
    include(FetchContent)
    if(NOT DEFINED THINKING_SOURCE_DIR)
        message(FATAL_ERROR "FetchContent smoke requires -DTHINKING_SOURCE_DIR=<repo>")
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
    set(THINKING_BUILTINS_DIR "")
    set(THINKING_BUILTINS_MANIFEST "")
else()
    find_package(thinking CONFIG REQUIRED)
endif()

add_executable(consumption_smoke main.cpp)
target_link_libraries(consumption_smoke PRIVATE thinking::runtime)
if(THINKING_BUILTINS_MANIFEST)
    target_compile_definitions(consumption_smoke PRIVATE
        THINKING_SMOKE_BUILTINS="${THINKING_BUILTINS_MANIFEST}")
endif()

add_executable(consumption_capi_smoke capi_smoke.cpp)
target_link_libraries(consumption_capi_smoke PRIVATE thinking::c)
