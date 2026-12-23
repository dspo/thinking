cmake_minimum_required(VERSION 3.24)

project(thinking VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

option(THINKING_BUILD_TESTS "Build tests" ${PROJECT_IS_TOP_LEVEL})

find_package(xxHash CONFIG REQUIRED)

function(thinking_strict_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endfunction()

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
thinking_strict_warnings(thinking_textfile)

if(THINKING_BUILD_TESTS)
    enable_testing()

    add_executable(textfile_hashline_test tests/hashline_test.cpp)
    target_link_libraries(textfile_hashline_test PRIVATE thinking_textfile)
    target_compile_features(textfile_hashline_test PRIVATE cxx_std_23)
    thinking_strict_warnings(textfile_hashline_test)
    add_test(NAME textfile_hashline COMMAND textfile_hashline_test)
endif()
