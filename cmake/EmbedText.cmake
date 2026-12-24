# 把文本文件（如 JS prelude）生成为 C++ 头文件里的原始字符串常量。
# 用法：
#   cmake -DINPUT=<file> -DOUTPUT=<header> -DSYMBOL=<identifier> -P EmbedText.cmake
if(NOT DEFINED INPUT OR NOT DEFINED OUTPUT OR NOT DEFINED SYMBOL)
    message(FATAL_ERROR "EmbedText requires -DINPUT, -DOUTPUT and -DSYMBOL")
endif()

file(READ "${INPUT}" _content)
set(_delimiter "EMB")
if(_content MATCHES "\\)${_delimiter}\"")
    message(FATAL_ERROR "EmbedText delimiter conflict in ${INPUT}")
endif()

get_filename_component(_guard "${OUTPUT}" NAME)
string(TOUPPER "${_guard}" _guard)
string(REPLACE "." "_" _guard "${_guard}")
string(REPLACE "-" "_" _guard "${_guard}")

file(WRITE "${OUTPUT}"
    "// 由 cmake/EmbedText.cmake 生成，勿手改源码。\n"
    "#pragma once\n"
    "#include <cstddef>\n"
    "namespace thinking::runtime::embedded {\n"
    "inline constexpr char ${SYMBOL}[] = R\"${_delimiter}(${_content})${_delimiter}\";\n"
    "inline constexpr std::size_t ${SYMBOL}Size = sizeof(${SYMBOL}) - 1;\n"
    "}  // namespace thinking::runtime::embedded\n")
