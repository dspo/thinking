# 项目 C++ 严格警告的统一施加入口（AGENTS.instructions.md §1.1）。
#
# 仅对项目目标施加，第三方 FetchContent/vcpkg 目标不套。
# 用法：thinking_enable_strict_warnings(<target>...)
include_guard(GLOBAL)

function(thinking_enable_strict_warnings)
    if(MSVC)
        set(_thinking_warnings
            "$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/WX>")
    else()
        set(_thinking_warnings
            "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic;-Wshadow;-Wnon-virtual-dtor;-Wold-style-cast;-Wcast-align;-Woverloaded-virtual;-Wconversion;-Wsign-conversion;-Werror>")
    endif()
    foreach(_target IN LISTS ARGN)
        target_compile_options(${_target} PRIVATE "${_thinking_warnings}")
    endforeach()
endfunction()
