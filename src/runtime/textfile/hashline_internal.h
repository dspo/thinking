// hashline 内部共享声明（hashline.cpp / snapshot_store.cpp / edit_patch.cpp 之间）。
// 不对外：公开契约见 hashline.h。
#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "runtime/textfile/hashline.h"

namespace thinking::edit::internal {

// ASCII 首尾去空白（' '、'\t'、'\r'）。
[[nodiscard]] std::string_view Trim(std::string_view s);
[[nodiscard]] std::string_view TrimStart(std::string_view s);

// 6 位大写 hex。
[[nodiscard]] bool IsValidTag(std::string_view tag);

// 整文件原始字节读入（二进制原样）；不可读 → nullopt。
[[nodiscard]] std::optional<std::string> ReadRaw(const std::string &path);

// 向警告列表追加（去重）。
void AddWarning(std::vector<std::string> *warnings, std::string_view msg);

// 以 sep 拼接。
[[nodiscard]] std::string Join(const std::vector<std::string> &parts, std::string_view sep);

// 区间分隔符宽容解析（parse_range）：`-`/`=`/`.`/空格/`…` 混连皆可，悬空分隔符坍缩为
// N.=N。返回 (start, end, 余下文本)。
struct Range {
    std::size_t start = 0;
    std::size_t end = 0;
    std::string_view rest;
};
[[nodiscard]] std::expected<Range, std::string> ParseRange(std::string_view s);

// 1 起始行号 → (n, 余下文本)。
[[nodiscard]] std::expected<std::pair<std::size_t, std::string_view>, std::string> ParseLid(
    std::string_view s);

// 行首是否 hashline 指令关键字（含本仓别名）。
[[nodiscard]] bool LooksLikeOpHeader(std::string_view trimmed);

// 行 diff：previous → current 的未变动段（0 起始偏移的 matched blocks，升序）。
struct MatchRun {
    std::size_t a = 0;
    std::size_t b = 0;
    std::size_t count = 0;
};
[[nodiscard]] std::vector<MatchRun> LineMatches(const std::vector<std::string_view> &a,
                                                const std::vector<std::string_view> &b);

}  // namespace thinking::edit::internal
