// hashline Edit 机制：内容指纹 / 归一 / persist / 内部工具 / patch 文法解析。
// 契约见 hashline.h。错误一律 std::expected（模型可读文案），无可捕获异常。
#include "runtime/textfile/hashline.h"

#include <xxhash.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <utility>

#include "runtime/textfile/hashline_internal.h"

namespace thinking::edit {

namespace {

constexpr std::string_view kBom = "\xEF\xBB\xBF";  // U+FEFF

[[nodiscard]] bool IsSpace(const char c) { return c == ' ' || c == '\t' || c == '\r'; }

// 容错警告文案（模型可读，逐 patch 去重）。
constexpr std::string_view kWarnBareBody =
    "Accepted body row(s) without the `+` prefix as literal content. Prefer explicit `+TEXT` "
    "rows so intent is unambiguous.";
constexpr std::string_view kWarnMinusBullet =
    "Kept `- `-prefixed Markdown bullet row(s) as literal content. The explicit form is "
    "`+- item`.";
constexpr std::string_view kWarnDiffOldRows =
    "Discarded `-old` row(s) from a hunk body: the PUT/CUT range already removes the old lines; "
    "the body carries only the NEW content as `+TEXT` rows.";
constexpr std::string_view kWarnBodylessColon =
    "Ignored a trailing `:` on a bodyless `CUT`. Body-less directives take no colon (e.g. "
    "`CUT N.=M`).";
constexpr std::string_view kWarnSnapshotRows =
    "Stripped read-output line-number prefixes (`N:` / `N|`) from every body row of a hunk; "
    "body rows are plain `+TEXT`, never pasted read rows.";
constexpr std::string_view kWarnEmptyPut =
    "Interpreted an empty `PUT N.=M:` body as deletion. Use `CUT N.=M` for bodyless deletes.";

// 体行：流式收集 + 出处行号（错误定位用）。
struct BodyRow {
    std::string text;
    std::size_t line_no = 0;
    bool bare = false;  // false = 模型显式写了 `+` 前缀
};

// 待归属体：已收行 + 悬空空行（后续体行证明其为体内容时才提交）。
struct PendingBody {
    std::vector<BodyRow> rows;
    std::vector<BodyRow> deferred_blanks;
};

[[nodiscard]] bool IsMinusRow(const BodyRow &r) {
    return r.bare && internal::TrimStart(r.text).starts_with('-');
}

// 剥引号（"..." / '...'）——路径含空格时的显式形状。
[[nodiscard]] std::string Unquote(std::string_view s) {
    if (s.size() >= 2 &&
        ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        return std::string(s.substr(1, s.size() - 2));
    }
    return std::string(s);
}

[[nodiscard]] std::string Clip(std::string_view s, std::size_t max_chars) {
    return std::string(s.substr(0, std::min(s.size(), max_chars)));
}

[[nodiscard]] std::expected<void, std::string> ExpectColon(const std::string_view s) {
    const std::string_view t = internal::Trim(s);
    if (t == ":") return {};
    return std::unexpected(std::format(
        "expected `:` terminator, got \"{}\". Body-bearing directives end with `:`: "
        "`PUT N.=M:` / `PUT <N:` / `PUT >N:`; body-less `CUT` has no colon (e.g. `CUT N.=M`). "
        "If you wrote `N:M` you most likely mistyped `N.=M:`.",
        Clip(t, 40)));
}

[[nodiscard]] std::expected<void, std::string> ExpectBodyless(const std::string_view s) {
    const std::string_view t = internal::Trim(s);
    if (t.empty() || t == ":") return {};  // 游离 `:` 由调用方出警告
    return std::unexpected(std::format(
        "expected end of line, got \"{}\". `CUT N.=M` takes no body: drop the `+TEXT` rows or "
        "put them under a `PUT N.=M:` / `PUT >N:` header.",
        Clip(t, 40)));
}

// `@name` 寄存器后缀：`N.=M @fn` / `<3 @fn`。返回 (name, 余下文本)；无 `@` → name 为空。
[[nodiscard]] std::expected<std::pair<std::string, std::string_view>, std::string> ParseRegister(
    const std::string_view tail) {
    const std::string_view t = internal::Trim(tail);
    if (!t.starts_with('@')) return std::make_pair(std::string(), t);
    std::string_view name = t.substr(1);
    const std::size_t sp = name.find_first_of(" \t");
    std::string_view rest;
    if (sp != std::string_view::npos) {
        rest = name.substr(sp);
        name = name.substr(0, sp);
    }
    const auto ok = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    };
    if (name.empty() || !std::ranges::all_of(name, ok)) {
        return std::unexpected(
            std::format("register name \"{}\" may not be empty and may only contain "
                        "[A-Za-z0-9_-]",
                        Clip(name, 40)));
    }
    return std::make_pair(std::string(name), rest);
}

// gap 定位符：`<N` / `>N` / `>$`。
struct GapLocator {
    Gap gap = Gap::None;
    std::size_t anchor = 0;
    std::string_view rest;
};

[[nodiscard]] std::expected<GapLocator, std::string> ParseGapLocator(const std::string_view s) {
    if (s.starts_with(">$")) return GapLocator{Gap::Tail, 0, s.substr(2)};
    const Gap pos = s.starts_with('<') ? Gap::Before : Gap::After;
    auto lid = internal::ParseLid(s.substr(1));
    if (!lid) {
        return std::unexpected(std::format("expected a line number after `{}` (e.g. `{}`)",
                                           s.front(), pos == Gap::Before ? "PUT <3:" : "PUT >3:"));
    }
    return GapLocator{pos, lid->first, lid->second};
}

// 块操作 `N*`：本实现不解析语法树，fail closed 并给出替代写法。
[[nodiscard]] std::optional<std::string> RejectBlock(const std::string_view rest,
                                                     const std::string_view verb) {
    if (!rest.starts_with('*')) return std::nullopt;
    return std::format(
        "block ops (`{} N*`) are not supported here; name the lines explicitly with `{} N.=M:` "
        "(replace) or `{} >M:` (insert after line M)",
        verb, verb, verb);
}

// PUT：`N.=M:` + 体 / `N.=M @r` / `<N:` / `<N @r` / `>N:` / `>N @r` / `>$:` / `>$ @r` /
// `<N`（匿名 gap 粘贴）。区间粘贴必须具名；gap 粘贴可匿名。
[[nodiscard]] std::expected<Op, std::string> ParsePut(std::string_view rest,
                                                      const std::size_t line_no) {
    Op op;
    op.kind = Op::Kind::Put;
    op.line_no = line_no;
    std::string_view tail;
    if (rest.starts_with('<') || rest.starts_with('>')) {
        auto gap = ParseGapLocator(rest);
        if (!gap) return std::unexpected(gap.error());
        if (auto blk = RejectBlock(gap->rest, "PUT")) return std::unexpected(*blk);
        op.gap = gap->gap;
        op.anchor = gap->anchor;
        tail = gap->rest;
    } else {
        auto range = internal::ParseRange(rest);
        if (!range) return std::unexpected(range.error());
        if (auto blk = RejectBlock(range->rest, "PUT")) return std::unexpected(*blk);
        op.span = true;
        op.start = range->start;
        op.end = range->end;
        tail = range->rest;
    }
    const bool has_reg = internal::Trim(tail).starts_with('@');
    auto reg = ParseRegister(tail);
    if (!reg) return std::unexpected(reg.error());
    if (has_reg) {
        op.kind = Op::Kind::Paste;
        op.reg = reg->first;
        if (!internal::Trim(reg->second).empty()) {
            return std::unexpected(
                std::format("register paste takes no body and nothing else after `@{}`; got \"{}\"",
                            op.reg, Clip(reg->second, 40)));
        }
        return op;
    }
    if (internal::Trim(reg->second).empty()) {
        if (op.span) {
            return std::unexpected(
                "a span `PUT N.=M` needs either `:` + `+TEXT` body rows (replace), or "
                "` @name` (paste a named register); to delete use `CUT N.=M`");
        }
        op.kind = Op::Kind::Paste;  // 匿名 gap 粘贴：`PUT <N` / `PUT >N`
        return op;
    }
    auto colon = ExpectColon(reg->second);
    if (!colon) return std::unexpected(colon.error());
    return op;
}

// CUT：`N.=M` / `N.=M @r`（别名 DEL）。
[[nodiscard]] std::expected<Op, std::string> ParseCut(std::string_view rest,
                                                      const std::size_t line_no) {
    Op op;
    op.kind = Op::Kind::Cut;
    op.line_no = line_no;
    op.span = true;
    auto range = internal::ParseRange(rest);
    if (!range) return std::unexpected(range.error());
    if (auto blk = RejectBlock(range->rest, "CUT")) return std::unexpected(*blk);
    op.start = range->start;
    op.end = range->end;
    auto reg = ParseRegister(range->rest);
    if (!reg) return std::unexpected(reg.error());
    op.reg = reg->first;
    auto bodyless = ExpectBodyless(reg->second);
    if (!bodyless) return std::unexpected(bodyless.error());
    return op;
}

// INS.* 别名 → gap PUT（`INS.PRE N:` ≡ `PUT <N:`，`INS.POST N:` ≡ `PUT >N:`，
// `INS.HEAD:` ≡ `PUT <1:`，`INS.TAIL:` ≡ `PUT >$:`）。
[[nodiscard]] std::expected<Op, std::string> ParseInsAlias(std::string_view rest,
                                                           const std::size_t line_no) {
    Op op;
    op.kind = Op::Kind::Put;
    op.line_no = line_no;
    std::expected<std::pair<std::size_t, std::string_view>, std::string> lid =
        std::make_pair(std::size_t{0}, std::string_view());
    if (rest.starts_with("PRE ")) {
        op.gap = Gap::Before;
        lid = internal::ParseLid(rest.substr(4));
    } else if (rest.starts_with("POST ")) {
        op.gap = Gap::After;
        lid = internal::ParseLid(rest.substr(5));
    } else if (rest.starts_with("HEAD")) {
        op.gap = Gap::Head;
        lid = std::make_pair(std::size_t{1}, rest.substr(4));
    } else if (rest.starts_with("TAIL")) {
        op.gap = Gap::Tail;
        lid = std::make_pair(std::size_t{0}, rest.substr(4));
    } else {
        return std::unexpected("unknown INS position (expected PRE/POST/HEAD/TAIL)");
    }
    if (!lid) return std::unexpected(lid.error());
    op.anchor = lid->first;
    auto colon = ExpectColon(lid->second);
    if (!colon) return std::unexpected(colon.error());
    return op;
}

// 一行的指令解析结果：op / 非指令 / 指令形状但畸形。
struct HeaderResult {
    std::optional<Op> op;
    std::optional<std::string> error;
    bool bodyless_colon = false;  // CUT 后跟游离 `:`
};

[[nodiscard]] HeaderResult Finish(std::expected<Op, std::string> parsed) {
    HeaderResult r;
    if (!parsed)
        r.error = parsed.error();
    else
        r.op = std::move(*parsed);
    return r;
}

[[nodiscard]] HeaderResult ParseOpHeader(const std::string_view trimmed,
                                         const std::size_t line_no) {
    HeaderResult r;
    if (trimmed.starts_with("PUT ")) return Finish(ParsePut(trimmed.substr(4), line_no));
    if (trimmed.starts_with("SWAP ")) return Finish(ParsePut(trimmed.substr(5), line_no));
    if (trimmed.starts_with("CUT ")) return Finish(ParseCut(trimmed.substr(4), line_no));
    if (trimmed.starts_with("DEL ")) {
        HeaderResult h = Finish(ParseCut(trimmed.substr(4), line_no));
        if (h.op && trimmed.ends_with(':')) h.bodyless_colon = true;
        return h;
    }
    if (trimmed.starts_with("INS.")) return Finish(ParseInsAlias(trimmed.substr(4), line_no));
    if (trimmed == "REM") {
        Op op;
        op.kind = Op::Kind::Rem;
        op.line_no = line_no;
        r.op = op;
        return r;
    }
    if (trimmed.starts_with("MV ")) {
        Op op;
        op.kind = Op::Kind::Mv;
        op.line_no = line_no;
        op.dest = Unquote(internal::Trim(trimmed.substr(3)));
        if (op.dest.empty())
            r.error = "`MV` needs a destination path";
        else
            r.op = op;
        return r;
    }
    if (trimmed == "MV") {
        r.error = "`MV` needs a destination path";
        return r;
    }
    return r;  // 非指令
}

// Markdown bullet：可选缩进 + `-` + 恰一个空格 + 内容。
[[nodiscard]] bool IsMdBullet(std::string_view t) {
    t = internal::TrimStart(t);
    if (!t.starts_with('-')) return false;
    t.remove_prefix(1);
    if (!t.starts_with(' ')) return false;
    t.remove_prefix(1);
    return !t.empty() && t.front() != ' ';
}

// 裸 `-` 行处置（resolve_minus_rows）。
[[nodiscard]] std::expected<void, ParseError> ResolveMinusRows(
    std::vector<BodyRow> *rowsPtr, std::vector<std::string> *warningsPtr) {
    auto &rows = *rowsPtr;
    auto &warnings = *warningsPtr;
    const auto first_minus =
        std::find_if(rows.begin(), rows.end(), [](const BodyRow &r) { return IsMinusRow(r); });
    if (first_minus == rows.end()) return {};

    bool all_bullet = true;
    bool has_explicit = false;
    bool has_explicit_bullet = false;
    for (const BodyRow &r : rows) {
        if (IsMinusRow(r) && !IsMdBullet(r.text)) all_bullet = false;
        if (!r.bare) {
            has_explicit = true;
            if (IsMdBullet(r.text)) has_explicit_bullet = true;
        }
    }
    if (all_bullet && (!has_explicit || has_explicit_bullet)) {
        internal::AddWarning(&warnings, kWarnMinusBullet);
        return {};
    }
    if (has_explicit && !all_bullet) {
        std::erase_if(rows, [](const BodyRow &r) { return IsMinusRow(r); });
        internal::AddWarning(&warnings, kWarnDiffOldRows);
        return {};
    }
    return std::unexpected(ParseError{
        first_minus->line_no,
        "`-` rows are unified-diff deletions, not hashline body content. The PUT/CUT range "
        "already removes the old lines; the body carries only the NEW content as `+TEXT` rows. "
        "For a literal Markdown bullet write `+- item`."});
}

// 读输出行号前缀 `N:` / `N|`。
[[nodiscard]] std::optional<std::pair<std::size_t, std::string_view>> StripLineNumberPrefix(
    const std::string_view s) {
    const std::string_view t = internal::TrimStart(s);
    std::size_t i = 0;
    while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
    if (i == 0 || i == t.size() || (t[i] != ':' && t[i] != '|')) return std::nullopt;
    std::size_t n = 0;
    const auto *digits = t.begin();
    std::from_chars(digits, digits + i, n);
    return std::make_pair(n, t.substr(i + 1));
}

// 裸体行若全部带读输出前缀则剥掉（stripBarePrefixesIfUniform）。
// 比纯 oh-my-pi 更宽容一点：显式 `+N:text`（模型把 Read 行加了 `+` 直接粘）也剥——
// 条件是全部非空行都带前缀且行号连续递增（读输出粘贴的强特征；`1: one` 这类字面映射
// 不会连续）。
void StripSnapshotPrefixesIfUniform(std::vector<BodyRow> *rowsPtr,
                                    std::vector<std::string> *warningsPtr,
                                    const std::optional<std::size_t> span_start) {
    auto &rows = *rowsPtr;
    std::optional<std::size_t> first;
    std::size_t expect = 0;
    bool any = false;
    bool all_bare = true;
    for (const BodyRow &r : rows) {
        if (internal::Trim(r.text).empty()) continue;
        const auto prefix = StripLineNumberPrefix(r.text);
        if (!prefix) return;
        if (!first) {
            first = prefix->first;
        } else if (prefix->first != expect) {
            return;  // 行号不连续递增：不是粘贴的读输出
        }
        expect = prefix->first + 1;
        any = true;
        all_bare = all_bare && r.bare;
    }
    if (!any) return;
    // 显式 `+N:text` 行只在首行编号恰等于本区间的起始行时才视为粘贴的读输出：否则
    // `+0:00 Intro` 这类时间/章节形状的合法内容会被误剥（oh-my-pi 只剥裸行）。
    if (!all_bare && (!span_start || first.value_or(0) != *span_start)) return;
    for (BodyRow &r : rows) {
        if (internal::Trim(r.text).empty()) continue;
        if (auto stripped = StripLineNumberPrefix(r.text)) r.text = std::string(stripped->second);
    }
    internal::AddWarning(warningsPtr, kWarnSnapshotRows);
}

// 裸区间头 `N.=M:` / `N-M:`（模型漏写 PUT）。
[[nodiscard]] bool IsBareRangeHeader(const std::string_view trimmed) {
    std::size_t i = 0;
    while (i < trimmed.size() && trimmed[i] >= '0' && trimmed[i] <= '9') ++i;
    if (i == 0) return false;
    std::size_t j = i;
    while (j < trimmed.size() &&
           (trimmed[j] == '.' || trimmed[j] == '=' || trimmed[j] == '-' || trimmed[j] == ' ')) {
        ++j;
    }
    if (j == i) return false;
    std::size_t k = j;
    while (k < trimmed.size() && trimmed[k] >= '0' && trimmed[k] <= '9') ++k;
    return k > j && internal::Trim(trimmed.substr(k)) == ":";
}

// apply_patch / 统一 diff 信封 / 裸区间头 / 裸行号污染检测。
[[nodiscard]] std::optional<std::string> DetectContamination(const std::string_view trimmed) {
    if (trimmed.starts_with("*** Update File:") || trimmed.starts_with("*** Add File:") ||
        trimmed.starts_with("*** Delete File:") || trimmed.starts_with("*** Move to:")) {
        return std::format(
            "\"{}\" is an apply_patch envelope; this is hashline grammar. Open each file with a "
            "`[path#TAG]` header (from your latest `read`) and edit with `PUT N.=M:` / "
            "`CUT N.=M` / `PUT >N:`.",
            Clip(trimmed, 48));
    }
    if (trimmed.starts_with("@@")) {
        return std::string(
            "unified-diff hunk header (`@@ -N,M +N,M @@`) is not valid in hashline. Drop the "
            "`@@` line and write `PUT N.=M:` for the lines you replace; body rows are `+TEXT` "
            "only, never `-old` or context rows.");
    }
    if (IsBareRangeHeader(trimmed)) {
        const std::string_view range = trimmed.substr(0, trimmed.size() - 1);
        return std::format(
            "bare range header \"{}\" is missing its verb: write `PUT {}:` to replace those "
            "lines with `+TEXT` body rows, or `CUT {}` to delete them.",
            Clip(trimmed, 48), Clip(range, 40), Clip(range, 40));
    }
    std::size_t i = 0;
    while (i < trimmed.size() && trimmed[i] >= '0' && trimmed[i] <= '9') ++i;
    if (i > 0 && i == trimmed.size()) {
        return std::format(
            "a bare line number needs a verb and both endpoints: `PUT {0}.={0}:` to replace line "
            "{0}, or `CUT {0}.={0}` to delete it.",
            trimmed);
    }
    return std::nullopt;
}

// 路径的词法归一（`./a.ts` ≡ `a.ts`），只用于 section 合并比较；绝对化在引擎编辑侧。
[[nodiscard]] std::string LexicalPath(const std::string_view p) {
    return std::filesystem::path(p).lexically_normal().string();
}

[[nodiscard]] bool IsFileLevel(const Op &op) {
    return op.kind == Op::Kind::Rem || op.kind == Op::Kind::Mv;
}

}  // namespace

// ---- 内部工具 ----

namespace internal {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && IsSpace(s.front())) s.remove_prefix(1);
    while (!s.empty() && IsSpace(s.back())) s.remove_suffix(1);
    return s;
}

std::string_view TrimStart(std::string_view s) {
    while (!s.empty() && IsSpace(s.front())) s.remove_prefix(1);
    return s;
}

bool IsValidTag(const std::string_view tag) {
    if (tag.size() != 6) return false;
    const auto is_hex = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    };
    return std::ranges::all_of(tag, is_hex);
}

void AddWarning(std::vector<std::string> *warnings, const std::string_view msg) {
    if (std::find(warnings->begin(), warnings->end(), msg) == warnings->end()) {
        warnings->emplace_back(msg);
    }
}

std::string Join(const std::vector<std::string> &parts, const std::string_view sep) {
    std::string out;
    for (const std::string &p : parts) {
        if (!out.empty()) out.append(sep);
        out.append(p);
    }
    return out;
}

std::expected<std::pair<std::size_t, std::string_view>, std::string> ParseLid(
    const std::string_view s) {
    std::string_view t = s;
    if (!t.empty() && t.front() == ' ') t.remove_prefix(1);
    if (t.empty() || t.front() < '1' || t.front() > '9') {
        return std::unexpected(
            std::format("expected a line number (non-zero digit prefix): \"{}\"", Clip(t, 40)));
    }
    std::size_t end = 0;
    while (end < t.size() && t[end] >= '0' && t[end] <= '9') ++end;
    std::size_t n = 0;
    const auto *digits = t.begin();
    const auto r = std::from_chars(digits, digits + end, n);
    if (r.ec != std::errc{} || std::cmp_not_equal(r.ptr - digits, end)) {
        return std::unexpected(std::format("line number overflow: \"{}\"", Clip(t, 40)));
    }
    return std::make_pair(n, t.substr(end));
}

std::expected<Range, std::string> ParseRange(const std::string_view s) {
    auto head = ParseLid(s);
    if (!head) return std::unexpected(head.error());
    const auto [start, rest] = *head;
    std::size_t i = 0;
    bool saw_sep = false;
    while (i < rest.size()) {
        const char b = rest[i];
        if (b == ' ' || b == '\t' || b == '-' || b == '.' || b == '=') {
            if (b != ' ' && b != '\t') saw_sep = true;
            ++i;
            continue;
        }
        if (rest.substr(i).starts_with("\xE2\x80\xA6")) {  // '…'
            saw_sep = true;
            i += 3;
            continue;
        }
        break;
    }
    if (i < rest.size() && rest[i] >= '1' && rest[i] <= '9') {
        auto tail = ParseLid(rest.substr(i));
        if (!tail) return std::unexpected(tail.error());
        const auto [end, after] = *tail;
        if (end < start) {
            return std::unexpected(std::format("range end {} is less than start {}", end, start));
        }
        return Range{start, end, after};
    }
    if (saw_sep && (i == rest.size() || rest[i] == ':')) {
        return Range{start, start, rest.substr(i)};  // 悬空分隔符 → N.=N
    }
    return Range{start, start, rest};  // 无分隔符 → 单行
}

std::optional<std::string> ReadRaw(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    std::string raw{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    if (f.bad()) return std::nullopt;
    return raw;
}

bool LooksLikeOpHeader(const std::string_view trimmed) {
    return trimmed.starts_with("PUT ") || trimmed.starts_with("SWAP ") ||
           trimmed.starts_with("CUT ") || trimmed.starts_with("DEL ") ||
           trimmed.starts_with("INS.") || trimmed.starts_with("PASTE.") ||
           trimmed.starts_with("MV ") || trimmed == "MV" || trimmed == "REM";
}

}  // namespace internal

// ---- 内容指纹 ----

std::vector<std::string_view> SplitLines(const std::string_view text) {
    std::vector<std::string_view> lines;
    for (std::size_t beg = 0; beg < text.size();) {
        const std::size_t nl = text.find('\n', beg);
        if (nl == std::string_view::npos) {
            lines.emplace_back(text.substr(beg));
            break;
        }
        lines.emplace_back(text.substr(beg, nl - beg));
        beg = nl + 1;
    }
    return lines;
}

bool HasBom(const std::string_view raw) { return raw.starts_with(kBom); }

bool DetectCrlf(const std::string_view raw) { return raw.contains("\r\n"); }

std::string NormalizeToLf(const std::string_view raw) {
    const std::string_view body = HasBom(raw) ? raw.substr(kBom.size()) : raw;
    std::string out;
    out.reserve(body.size());
    for (std::size_t i = 0; i < body.size(); ++i) {
        if (body[i] == '\r') {
            if (i + 1 < body.size() && body[i + 1] == '\n') continue;  // CRLF：弃 \r 留 \n
            out.push_back('\n');                                       // 孤立 CR → LF
        } else {
            out.push_back(body[i]);
        }
    }
    return out;
}

std::string Tag(const std::string_view content) {
    const std::string lf = NormalizeToLf(content);
    std::string normalized;
    normalized.reserve(lf.size());
    bool first = true;
    for (std::string_view line : SplitLines(lf)) {
        while (!line.empty() &&
               (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
            line.remove_suffix(1);  // 行尾空白不参与指纹
        }
        if (!first) normalized.push_back('\n');
        normalized.append(line);
        first = false;
    }
    const std::uint32_t h = XXH32(normalized.data(), normalized.size(), 0);
    return std::format("{:06X}", h & 0xFFFFFFu);
}

std::string TagOfRawFile(const std::string_view raw) { return Tag(raw); }

std::string Persist(const std::string_view lf_text, const bool crlf, const bool bom) {
    std::string out;
    out.reserve(lf_text.size() + kBom.size() + 2);
    if (bom) out.append(kBom);
    if (crlf) {
        std::size_t beg = 0;
        bool first = true;
        for (;;) {
            const std::size_t nl = lf_text.find('\n', beg);
            const std::string_view seg =
                nl == std::string_view::npos ? lf_text.substr(beg) : lf_text.substr(beg, nl - beg);
            if (!first) out.append("\r\n");
            out.append(seg);
            first = false;
            if (nl == std::string_view::npos) break;
            beg = nl + 1;
        }
    } else {
        out.append(lf_text);
    }
    return out;
}

// ---- patch 解析 ----

std::expected<ParsedPatch, ParseError> ParsePatch(const std::string_view patch) {
    ParsedPatch result;
    std::optional<PendingBody> pending;
    // 最近一个 op 的种类（体行归属校验：体只能跟在 `:` op 之后）。
    std::optional<Op::Kind> last_kind;

    // 待归属体 flush：归属最近 section 的最近 op；空 span PUT 体 → CUT；空 gap PUT 体 → 报错。
    auto flush_body = [&]() -> std::optional<ParseError> {
        if (!pending) return std::nullopt;
        PendingBody pb = std::move(*pending);
        pending.reset();
        pb.deferred_blanks.clear();  // 尾部悬空空行属排版噪音

        if (auto minus = ResolveMinusRows(&pb.rows, &result.warnings); !minus) {
            return minus.error();
        }
        const Op *owner = (result.files.empty() || result.files.back().ops.empty())
                              ? nullptr
                              : &result.files.back().ops.back();
        StripSnapshotPrefixesIfUniform(
            &pb.rows, &result.warnings,
            owner && owner->span ? std::optional<std::size_t>(owner->start) : std::nullopt);
        std::vector<std::string> body;
        body.reserve(pb.rows.size());
        for (BodyRow &r : pb.rows) body.push_back(std::move(r.text));

        if (result.files.empty() || result.files.back().ops.empty()) {
            return ParseError{pb.rows.front().line_no,
                              "body rows have no hunk to belong to — put them under a "
                              "`PUT N.=M:` / `PUT <N:` / `PUT >N:` header"};
        }
        Op &last = result.files.back().ops.back();
        if (last.kind == Op::Kind::Put) {
            if (body.empty()) {
                if (last.span) {
                    internal::AddWarning(&result.warnings, kWarnEmptyPut);
                    last.kind = Op::Kind::Cut;
                    last.reg.clear();
                } else {
                    return ParseError{
                        last.line_no,
                        "`PUT <N:` / `PUT >N:` has no body rows — a gap PUT inserts at least "
                        "one `+TEXT` row; use `CUT N.=M` for bodyless deletes"};
                }
            } else {
                last.body = std::move(body);
            }
        } else if (last.kind == Op::Kind::Cut || last.kind == Op::Kind::Paste) {
            if (!body.empty()) {
                return ParseError{
                    pb.rows.front().line_no,
                    std::format("`{}` takes no body rows; `+TEXT` rows belong under a `:` op "
                                "such as `PUT N.=M:` / `PUT >N:`",
                                last.kind == Op::Kind::Cut ? "CUT N.=M" : "PUT … @name")};
            }
        } else {
            return ParseError{pb.rows.front().line_no, "`REM` / `MV` take no body rows"};
        }
        return std::nullopt;
    };

    const std::vector<std::string_view> raw_lines = SplitLines(patch);
    for (std::size_t idx = 0; idx < raw_lines.size(); ++idx) {
        const std::size_t line_no = idx + 1;
        std::string_view line = raw_lines[idx];
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::string_view trimmed = internal::Trim(line);

        // 可选信封标记。
        if (trimmed == "*** Begin Patch" || trimmed == "*** End Patch") continue;
        if (auto contamination = DetectContamination(trimmed)) {
            return std::unexpected(ParseError{line_no, *contamination});
        }

        // 空行：体内在途 → 悬空；体外 → 排版。
        if (trimmed.empty()) {
            if (pending) pending->deferred_blanks.push_back({std::string(line), line_no, true});
            continue;
        }

        // section 头。
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            const std::string_view inner = trimmed.substr(1, trimmed.size() - 2);
            const std::size_t hash = inner.rfind('#');
            const std::string_view tag = hash == std::string_view::npos
                                             ? std::string_view()
                                             : internal::Trim(inner.substr(hash + 1));
            if (hash == std::string_view::npos || !internal::IsValidTag(tag)) {
                return std::unexpected(ParseError{
                    line_no,
                    std::format("section header \"{}\" is missing a valid 6-hex snapshot tag. "
                                "Copy the exact `[path#TAG]` header from your latest `read` (or "
                                "`write`/`grep`) of this file; never invent a tag.",
                                Clip(trimmed, 80))});
            }
            if (auto e = flush_body(); e) return std::unexpected(*e);
            FilePatch fp;
            fp.path = Unquote(internal::Trim(inner.substr(0, hash)));
            fp.tag = std::string(tag);
            std::ranges::transform(fp.tag, fp.tag.begin(), [](char c) {
                return c >= 'a' && c <= 'f' ? static_cast<char>(c - 'a' + 'A') : c;
            });
            result.files.push_back(std::move(fp));
            last_kind.reset();
            continue;
        }

        // 指令行。
        HeaderResult head = ParseOpHeader(trimmed, line_no);
        if (head.error) return std::unexpected(ParseError{line_no, *head.error});
        if (head.op) {
            if (auto e = flush_body(); e) return std::unexpected(*e);
            if (result.files.empty()) {
                return std::unexpected(ParseError{
                    line_no,
                    "op before any `[path#TAG]` section header — open the file with the exact "
                    "header from your latest `read` first"});
            }
            FilePatch &sec = result.files.back();
            const bool new_file_level = IsFileLevel(*head.op);
            const bool has_file_level =
                std::ranges::any_of(sec.ops, [](const Op &o) { return IsFileLevel(o); });
            if (has_file_level ||
                (new_file_level && head.op->kind == Op::Kind::Rem && !sec.ops.empty())) {
                return std::unexpected(ParseError{
                    line_no,
                    "only one file-level op (`REM` or `MV`) per file, and `REM` cannot be "
                    "combined with line ops; put `MV DEST` after the line ops it should "
                    "precede"});
            }
            if (head.bodyless_colon) internal::AddWarning(&result.warnings, kWarnBodylessColon);
            sec.ops.push_back(std::move(*head.op));
            last_kind = sec.ops.back().kind;
            if (sec.ops.back().kind == Op::Kind::Put) pending.emplace();
            continue;
        }

        // 体行 `+TEXT`。
        if (line.starts_with('+')) {
            std::string_view rest = line.substr(1);
            const std::string_view t = internal::Trim(rest);
            // 字面转义：`+\PUT …`（反斜杠须紧跟 `+`）写入去掉该反斜杠的字面指令形状行，
            // 其余缩进原样保留。
            if (rest.starts_with('\\') &&
                internal::LooksLikeOpHeader(internal::Trim(rest.substr(1)))) {
                rest = rest.substr(1);
            } else if (internal::LooksLikeOpHeader(t) || IsBareRangeHeader(t)) {
                // fail closed：带 `+` 的指令行被当文本写入是最常见的静默损坏源。
                return std::unexpected(ParseError{
                    line_no,
                    std::format("body row \"+{}\" is itself a valid hunk header, so it would be "
                                "inserted into the file as literal text instead of being "
                                "executed. Ops are never `+`-prefixed — drop the `+` to run it "
                                "(nothing was written). To write this line literally, escape it "
                                "as `+\\{}`.",
                                Clip(t, 60), Clip(t, 60))});
            }
            if (!pending) {
                if (last_kind && (*last_kind == Op::Kind::Cut || *last_kind == Op::Kind::Paste)) {
                    return std::unexpected(ParseError{
                        line_no,
                        std::format("`{}` takes no body rows; `+TEXT` rows belong under a `:` op "
                                    "such as `PUT N.=M:` / `PUT >N:`",
                                    *last_kind == Op::Kind::Cut ? "CUT N.=M" : "PUT … @name")});
                }
                return std::unexpected(ParseError{
                    line_no,
                    std::format("payload line has no preceding `:` hunk header. Put `+TEXT` rows "
                                "under `PUT N.=M:` / `PUT <N:` / `PUT >N:`. Got \"+{}\".",
                                Clip(rest, 48))});
            }
            auto &pb = *pending;
            if (!pb.deferred_blanks.empty()) {
                pb.rows.insert(pb.rows.end(), pb.deferred_blanks.begin(), pb.deferred_blanks.end());
                pb.deferred_blanks.clear();
            }
            pb.rows.push_back({std::string(rest), line_no, false});
            continue;
        }

        if (pending) {
            // 体内非指令行：指令形状（畸形）→ fail closed；读输出行 / 裸体行 → 容错收下。
            if (internal::LooksLikeOpHeader(trimmed)) {
                return std::unexpected(ParseError{
                    line_no,
                    std::format("malformed op header \"{}\" inside a hunk body. Body rows are "
                                "`+TEXT`; ops are `PUT N.=M:` / `CUT N.=M` / `PUT <N:` / "
                                "`PUT >N:` / `MV DEST` / `REM`.",
                                Clip(trimmed, 60))});
            }
            if (IsBareRangeHeader(trimmed)) {
                auto why = DetectContamination(trimmed);
                return std::unexpected(ParseError{
                    line_no, why.value_or(std::string("bare range header inside a hunk body"))});
            }
            const bool minus = internal::TrimStart(line).starts_with('-');
            auto &pb = *pending;
            if (!pb.deferred_blanks.empty()) {
                pb.rows.insert(pb.rows.end(), pb.deferred_blanks.begin(), pb.deferred_blanks.end());
                pb.deferred_blanks.clear();
                internal::AddWarning(&result.warnings, kWarnBareBody);
            }
            pb.rows.push_back({std::string(line), line_no, true});
            if (!minus) internal::AddWarning(&result.warnings, kWarnBareBody);
            continue;
        }

        // 顶层裸行：读输出行残留 / 其它 → 无头 payload 报错。
        const bool read_row = StripLineNumberPrefix(trimmed).has_value();
        return std::unexpected(ParseError{
            line_no,
            std::format("unrecognized line \"{}\"{} Hunk headers are `PUT N.=M:` / `CUT N.=M` / "
                        "`PUT <N:` / `PUT >N:` / `MV DEST` / `REM`; body rows start with `+`.",
                        Clip(trimmed, 60),
                        read_row
                            ? " (a pasted read-output row: patch lines are ops and `+TEXT` body "
                              "rows, never `N:text` rows)."
                            : ".")});
    }

    if (auto e = flush_body(); e) return std::unexpected(*e);
    if (result.files.empty()) {
        return std::unexpected(ParseError{0, "patch contains no [PATH#TAG] section"});
    }

    // 同路径 section 合并：同 tag 视作同一快照的先后补丁；异 tag = 混引不同 read，拒收。
    std::vector<FilePatch> merged;
    for (FilePatch &section : result.files) {
        FilePatch *existing = nullptr;
        for (FilePatch &m : merged) {
            if (LexicalPath(m.path) == LexicalPath(section.path)) {
                existing = &m;
                break;
            }
        }
        if (existing == nullptr) {
            merged.push_back(std::move(section));
            continue;
        }
        if (existing->tag != section.tag) {
            return std::unexpected(ParseError{
                0, std::format("two sections open {} with different tags (#{} then #{}) — they "
                               "cite different reads of one file. Re-read it and re-issue the "
                               "edits under the fresh single [path#tag] header, or split them "
                               "into separate Edit calls.",
                               existing->path, existing->tag, section.tag)});
        }
        const bool a = std::ranges::any_of(existing->ops, IsFileLevel);
        const bool b = std::ranges::any_of(section.ops, IsFileLevel);
        if (a && b) {
            return std::unexpected(
                ParseError{0, "only one file-level op (`REM` or `MV`) per file"});
        }
        existing->ops.insert(existing->ops.end(), section.ops.begin(), section.ops.end());
    }
    result.files = std::move(merged);
    return result;
}

}  // namespace thinking::edit
