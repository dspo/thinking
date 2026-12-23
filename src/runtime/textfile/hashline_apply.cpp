// hashline Edit 机制：apply（含寄存器 CUT/PASTE）、编辑预览、seen 行收集、行级差异。
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <limits>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <utility>

#include "runtime/textfile/hashline.h"
#include "runtime/textfile/hashline_internal.h"

namespace thinking::edit {

namespace {

using internal::MatchRun;

// 回前向应用前的具体编辑（Put/Paste → Swap/Ins；Cut → Del）。
struct Resolved {
    enum class Kind { Swap, Del, Ins };
    Kind kind = Kind::Swap;
    std::size_t start = 0;  // Swap/Del：1 起始闭区间
    std::size_t end = 0;
    Gap gap = Gap::None;  // Ins
    std::size_t anchor = 0;
    std::vector<std::string> body;
    std::size_t line_no = 0;

    [[nodiscard]] std::size_t PrimaryLine() const {
        if (kind == Kind::Ins) {
            switch (gap) {
                case Gap::Before:
                    return anchor;
                case Gap::After:
                    return anchor + 1;
                case Gap::Head:
                    return 1;
                case Gap::Tail:
                    return std::numeric_limits<std::size_t>::max();
                case Gap::None:
                    break;
            }
        }
        return start;
    }
};

[[nodiscard]] std::optional<std::string> ValidateRange(const std::size_t start,
                                                       const std::size_t end,
                                                       const std::size_t len) {
    if (start == 0 || end == 0) return std::string("line numbers must be >= 1");
    if (start > end) return std::format("range start {} is greater than end {}", start, end);
    if (end > len) return std::format("range end {} out of bounds (file has {} lines)", end, len);
    return std::nullopt;
}

// 行的净括号平衡（()[]{}），跳过 `//` 与 `/* */` 注释、字符串字面量与反引号模板。
[[nodiscard]] int NetBalance(const std::string_view line) {
    int balance = 0;
    bool in_string = false;
    char quote = '\0';
    bool in_block_comment = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        const char next = i + 1 < line.size() ? line[i + 1] : '\0';
        if (in_block_comment) {
            if (c == '*' && next == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (in_string) {
            if (c == '\\') {
                ++i;
                continue;
            }
            if (c == quote) in_string = false;
            continue;
        }
        if (c == '/' && next == '/') break;
        if (c == '/' && next == '*') {
            in_block_comment = true;
            ++i;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') {
            in_string = true;
            quote = c;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            ++balance;
        } else if (c == ')' || c == ']' || c == '}') {
            --balance;
        }
    }
    return balance;
}

// SWAP 体边界修剪（repair_boundaries）：体回声了紧邻区间上/下方的行时剪掉。下方回声仅在
// 回声行为 closer/中性（净平衡 ≤ 0）时剪；上方回声仅在 opener/中性（≥ 0）时剪；体至少
// 保留一行（否则 SWAP 静默变 DEL）。
// 修剪不再静默：剪掉的行数经 *trimmed 报给响应（oh-my-pi 现已改为「体行原样应用或拒绝」，
// 本仓保留修剪——它正是「体回声上下文」这一常见手滑的纠正——但显式告知）。
[[nodiscard]] std::vector<std::string> RepairBoundaries(const std::vector<std::string> &lines,
                                                        const std::size_t start,
                                                        const std::size_t end,
                                                        const std::vector<std::string> &body,
                                                        std::size_t *trimmed) {
    if (body.empty()) return body;
    std::vector<std::string> repaired = body;
    while (repaired.size() > 1 && end < lines.size()) {
        if (repaired.back() == lines[end] && NetBalance(repaired.back()) <= 0) {
            repaired.pop_back();
            ++*trimmed;
        } else {
            break;
        }
    }
    while (repaired.size() > 1 && start >= 2) {
        if (repaired.front() == lines[start - 2] && NetBalance(repaired.front()) >= 0) {
            repaired.erase(repaired.begin());
            ++*trimmed;
        } else {
            break;
        }
    }
    return repaired;
}

// 预览/诊断用的编辑脚本行：' ' 保留（两侧都有号）、'-' 删除（旧号）、'+' 插入（新号）。
struct DiffLine {
    char tag = ' ';
    std::string_view text;
    std::size_t old_no = 0;
    std::size_t new_no = 0;
};

// 出身表 → 编辑脚本：Del(旧) → Ins(新) → Eq 的行序即 GNU unified 惯例。
[[nodiscard]] std::vector<DiffLine> BuildScript(const std::string_view old_lf,
                                                const ApplyResult &applied) {
    const std::vector<std::string_view> old_lines = SplitLines(old_lf);
    const std::vector<std::string_view> new_lines = SplitLines(applied.text);
    std::vector<DiffLine> script;
    script.reserve(old_lines.size() + new_lines.size());
    std::size_t oi = 0;
    std::vector<DiffLine> pending_ins;
    for (std::size_t j = 0; j < new_lines.size(); ++j) {
        const std::size_t origin = j < applied.line_origin.size() ? applied.line_origin[j] : j;
        if (origin < applied.old_line_count) {
            while (oi < origin) {
                script.push_back({'-', old_lines[oi], oi + 1, 0});
                ++oi;
            }
            script.insert(script.end(), pending_ins.begin(), pending_ins.end());
            pending_ins.clear();
            script.push_back({' ', new_lines[j], origin + 1, j + 1});
            oi = origin + 1;
        } else {
            pending_ins.push_back({'+', new_lines[j], 0, j + 1});
        }
    }
    while (oi < old_lines.size()) {
        script.push_back({'-', old_lines[oi], oi + 1, 0});
        ++oi;
    }
    script.insert(script.end(), pending_ins.begin(), pending_ins.end());
    return script;
}

// 变更行 → 上下文窗口 [begin, end)；窗间 Eq 间隔 ≤ 2*ctx 则并入同一窗。
[[nodiscard]] std::vector<std::pair<std::size_t, std::size_t>> Windows(
    const std::vector<DiffLine> &script, const std::size_t ctx) {
    std::vector<std::size_t> changed_idx;
    for (std::size_t i = 0; i < script.size(); ++i) {
        if (script[i].tag != ' ') changed_idx.push_back(i);
    }
    std::vector<std::pair<std::size_t, std::size_t>> windows;
    for (std::size_t k = 0; k < changed_idx.size();) {
        std::size_t end = changed_idx[k] + 1;
        std::size_t k2 = k + 1;
        while (k2 < changed_idx.size() && changed_idx[k2] - end <= 2 * ctx) {
            end = changed_idx[k2] + 1;
            ++k2;
        }
        const std::size_t begin = changed_idx[k] > ctx ? changed_idx[k] - ctx : 0;
        windows.emplace_back(begin, std::min(end + ctx, script.size()));
        k = k2;
    }
    return windows;
}

// ---- patience 行 diff ----

struct Anchor {
    std::size_t a;
    std::size_t b;
};

void MatchRec(const std::vector<std::string_view> &a, const std::size_t a0, const std::size_t a1,
              const std::vector<std::string_view> &b, const std::size_t b0, const std::size_t b1,
              std::vector<MatchRun> *out) {
    std::size_t ia = a0;
    std::size_t ib = b0;
    std::size_t end_a = a1;
    std::size_t end_b = b1;
    // 公共前缀。
    while (ia < end_a && ib < end_b && a[ia] == b[ib]) {
        ++ia;
        ++ib;
    }
    if (ia > a0) out->push_back({a0, b0, ia - a0});
    // 公共后缀（先计数，递归后输出以保持升序）。
    std::size_t suffix = 0;
    while (end_a > ia && end_b > ib && a[end_a - 1] == b[end_b - 1]) {
        --end_a;
        --end_b;
        ++suffix;
    }
    if (ia < end_a && ib < end_b) {
        // 两侧都唯一的行 → 锚点；对 b 位置做最长递增子序列（patience sorting）。
        struct Count {
            std::size_t a = 0;
            std::size_t b = 0;
            std::size_t first_b = 0;
        };
        std::unordered_map<std::string_view, Count> counts;
        counts.reserve((end_a - ia) * 2);
        for (std::size_t i = ia; i < end_a; ++i) ++counts[a[i]].a;
        for (std::size_t j = ib; j < end_b; ++j) {
            Count &c = counts[b[j]];
            if (c.b++ == 0) c.first_b = j;
        }
        std::vector<Anchor> anchors;
        for (std::size_t i = ia; i < end_a; ++i) {
            const Count &c = counts.at(a[i]);
            if (c.a == 1 && c.b == 1) anchors.push_back({i, c.first_b});
        }
        if (!anchors.empty()) {
            // LIS（按 b 升序；anchors 已按 a 升序）。tails[k] = 长度 k+1 的 LIS 末锚点下标；
            // link[k] = 以 k 结尾的 LIS 中 k 的前驱（无前驱则等于 k）。
            std::vector<std::size_t> tails;
            std::vector<std::size_t> link(anchors.size(), 0);
            for (std::size_t k = 0; k < anchors.size(); ++k) {
                std::size_t lo = 0;
                std::size_t hi = tails.size();
                while (lo < hi) {
                    const std::size_t mid = (lo + hi) / 2;
                    if (anchors[tails[mid]].b < anchors[k].b)
                        lo = mid + 1;
                    else
                        hi = mid;
                }
                link[k] = lo > 0 ? tails[lo - 1] : k;
                if (lo == tails.size())
                    tails.push_back(k);
                else
                    tails[lo] = k;
            }
            std::vector<Anchor> lis;
            for (std::size_t k = tails.back();; k = link[k]) {
                lis.push_back(anchors[k]);
                if (link[k] == k) break;
            }
            std::ranges::reverse(lis);
            std::size_t pa = ia;
            std::size_t pb = ib;
            for (const Anchor &anc : lis) {
                MatchRec(a, pa, anc.a, b, pb, anc.b, out);
                out->push_back({anc.a, anc.b, 1});
                pa = anc.a + 1;
                pb = anc.b + 1;
            }
            MatchRec(a, pa, end_a, b, pb, end_b, out);
        }
    }
    if (suffix > 0) out->push_back({end_a, end_b, suffix});
}

}  // namespace

namespace internal {

std::vector<MatchRun> LineMatches(const std::vector<std::string_view> &a,
                                  const std::vector<std::string_view> &b) {
    std::vector<MatchRun> runs;
    MatchRec(a, 0, a.size(), b, 0, b.size(), &runs);
    std::vector<MatchRun> merged;
    for (const MatchRun &r : runs) {
        if (r.count == 0) continue;
        if (!merged.empty()) {
            MatchRun &last = merged.back();
            if (last.a + last.count == r.a && last.b + last.count == r.b) {
                last.count += r.count;
                continue;
            }
        }
        merged.push_back(r);
    }
    return merged;
}

}  // namespace internal

std::vector<UnchangedRun> UnchangedRuns(const std::string_view previous,
                                        const std::string_view current) {
    const std::vector<std::string_view> a = SplitLines(previous);
    const std::vector<std::string_view> b = SplitLines(current);
    std::vector<UnchangedRun> runs;
    for (const internal::MatchRun &m : internal::LineMatches(a, b)) {
        runs.push_back({m.a + 1, m.b + 1, m.count});
    }
    return runs;
}

// ---- apply ----

std::expected<ApplyResult, std::string> Apply(const std::string_view lf_text,
                                              const std::vector<Op> &ops, Registers *regs) {
    const std::vector<std::string_view> src = SplitLines(lf_text);
    std::vector<std::string> lines;
    lines.reserve(src.size());
    for (std::string_view l : src) lines.emplace_back(l);
    const std::size_t n = lines.size();

    // 寄存器事务：全部成功才写回 *regs。
    Registers fork = regs ? *regs : Registers();

    std::vector<Resolved> resolved;
    resolved.reserve(ops.size());
    for (const Op &op : ops) {
        Resolved r;
        r.line_no = op.line_no;
        switch (op.kind) {
            case Op::Kind::Put:
            case Op::Kind::Paste: {
                std::vector<std::string> body = op.body;
                if (op.kind == Op::Kind::Paste) {
                    const auto it = fork.find(op.reg);
                    if (it == fork.end() || it->second.empty()) {
                        const std::string who =
                            op.reg.empty() ? "the anonymous register" : "register @" + op.reg;
                        return std::unexpected(std::format(
                            "line {}: {} is empty — `CUT N.=M @{}` (or an unlabeled `CUT`) must "
                            "run before the paste that uses it",
                            op.line_no, who, op.reg.empty() ? "name" : op.reg));
                    }
                    body = it->second;
                }
                if (op.span) {
                    r.kind = Resolved::Kind::Swap;
                    r.start = op.start;
                    r.end = op.end;
                } else {
                    r.kind = Resolved::Kind::Ins;
                    r.gap = op.gap;
                    r.anchor = op.anchor;
                }
                r.body = std::move(body);
                break;
            }
            case Op::Kind::Cut: {
                r.kind = Resolved::Kind::Del;
                r.start = op.start;
                r.end = op.end;
                if (auto e = ValidateRange(op.start, op.end, n)) return std::unexpected(*e);
                // 从原文捕获（任何删除生效前）。
                fork[op.reg].assign(lines.begin() + static_cast<std::ptrdiff_t>(op.start - 1),
                                    lines.begin() + static_cast<std::ptrdiff_t>(op.end));
                break;
            }
            case Op::Kind::Rem:
            case Op::Kind::Mv:
                return std::unexpected("file-level op (`REM` / `MV`) is not a line edit");
        }
        resolved.push_back(std::move(r));
    }

    std::vector<std::string> result_warnings;
    // 逐 op 校验（行界 / INS 体非空 / INS 锚界）。
    for (Resolved &r : resolved) {
        switch (r.kind) {
            case Resolved::Kind::Swap: {
                if (auto e = ValidateRange(r.start, r.end, n)) return std::unexpected(*e);
                std::size_t trimmed = 0;
                r.body = RepairBoundaries(lines, r.start, r.end, r.body, &trimmed);
                if (trimmed > 0) {
                    result_warnings.push_back(std::format(
                        "Trimmed {} body row(s) that echoed the lines adjacent to the range "
                        "(the body is only the NEW content; keepers are never restated). If "
                        "you meant those rows as new content, re-issue them as a separate "
                        "`PUT >N:`.",
                        trimmed));
                }
                break;
            }
            case Resolved::Kind::Del:
                break;
            case Resolved::Kind::Ins: {
                if (r.body.empty()) return std::unexpected("gap PUT op body must not be empty");
                if ((r.gap == Gap::Before || r.gap == Gap::After) &&
                    (r.anchor == 0 || r.anchor > n)) {
                    return std::unexpected(std::format(
                        "gap anchor line {} out of bounds (file has {} lines)", r.anchor, n));
                }
                break;
            }
        }
    }

    // 消费区间（Swap/Del）两两不重叠。
    std::vector<std::pair<std::size_t, std::size_t>> consumed;  // 1 起始 [start, end]
    for (const Resolved &r : resolved) {
        if (r.kind == Resolved::Kind::Ins) continue;
        for (const auto &[os, oe] : consumed) {
            if (os <= r.end && r.start <= oe) {
                return std::unexpected(std::format(
                    "op range {}..={} overlaps existing range {}..={}; issue ONE hunk per range "
                    "— the body is only the final content, never a before/after pair",
                    r.start, r.end, os, oe));
            }
        }
        consumed.emplace_back(r.start, r.end);
    }

    // 插入点落入消费区间 → 回前向应用会吞掉插入行，拒收。
    for (const Resolved &r : resolved) {
        if (r.kind != Resolved::Kind::Ins) continue;
        if (r.gap == Gap::Tail) continue;  // 文件尾 p = n，无消费区间可达
        // Head 的插入点 p = 0：与「消费区间从第 1 行起」的 PUT/CUT 同 patch 时，回前向应用会
        // 先插入再 erase [0,M)，把插入行连同原 1..M 行一起吞掉——与 PUT <1: 同样拒收。
        const std::size_t p =
            r.gap == Gap::Head ? 0 : (r.gap == Gap::Before ? r.anchor - 1 : r.anchor);
        for (const auto &[s, e] : consumed) {
            if (p >= s - 1 && p <= e - 1) {
                return std::unexpected(std::format(
                    "gap insertion at line {} falls inside op range {}..={} and would be "
                    "swallowed by that PUT/CUT; fold the inserted content into that PUT, or use "
                    "an anchor outside the range",
                    r.anchor, s, e));
            }
        }
    }

    // 回前向应用：主行号降序稳定排序——原始行号不漂移。
    std::stable_sort(resolved.begin(), resolved.end(), [](const Resolved &a, const Resolved &b) {
        return a.PrimaryLine() > b.PrimaryLine();
    });

    std::vector<std::size_t> ids(n);
    std::iota(ids.begin(), ids.end(), 0);
    std::size_t fresh = n;
    for (const Resolved &r : resolved) {
        switch (r.kind) {
            case Resolved::Kind::Swap: {
                const auto s = static_cast<std::ptrdiff_t>(r.start - 1);
                const auto e = static_cast<std::ptrdiff_t>(r.end);
                lines.erase(lines.begin() + s, lines.begin() + e);
                ids.erase(ids.begin() + s, ids.begin() + e);
                for (std::size_t i = 0; i < r.body.size(); ++i) {
                    const auto at = s + static_cast<std::ptrdiff_t>(i);
                    lines.insert(lines.begin() + at, r.body[i]);
                    ids.insert(ids.begin() + at, fresh++);
                }
                break;
            }
            case Resolved::Kind::Del: {
                const auto s = static_cast<std::ptrdiff_t>(r.start - 1);
                const auto e = static_cast<std::ptrdiff_t>(r.end);
                lines.erase(lines.begin() + s, lines.begin() + e);
                ids.erase(ids.begin() + s, ids.begin() + e);
                break;
            }
            case Resolved::Kind::Ins: {
                std::size_t at0 = lines.size();
                switch (r.gap) {
                    case Gap::Head:
                        at0 = 0;
                        break;
                    case Gap::Tail:
                        at0 = lines.size();
                        break;
                    case Gap::Before:
                        at0 = r.anchor - 1;
                        break;
                    case Gap::After:
                        at0 = r.anchor;
                        break;
                    case Gap::None:
                        break;
                }
                const auto at = static_cast<std::ptrdiff_t>(at0);
                for (std::size_t i = 0; i < r.body.size(); ++i) {
                    lines.insert(lines.begin() + at + static_cast<std::ptrdiff_t>(i), r.body[i]);
                    ids.insert(ids.begin() + at + static_cast<std::ptrdiff_t>(i), fresh++);
                }
                break;
            }
        }
    }

    ApplyResult result;
    result.old_line_count = n;
    result.line_origin = std::move(ids);
    result.warnings = std::move(result_warnings);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) result.text.push_back('\n');
        result.text.append(lines[i]);
    }
    // 文本形状约定：输入以 '\n' 结尾 ⇔ 末行换行终止；输出保持（"a\nb\n" 不会被改成 "a\nb"）。
    if (!result.text.empty() && lf_text.ends_with('\n')) result.text.push_back('\n');
    if (regs) *regs = std::move(fork);
    return result;
}

// ---- 预览 ----

std::string CompactPreview(const std::string_view old_lf, const ApplyResult &applied) {
    const std::vector<DiffLine> script = BuildScript(old_lf, applied);
    const bool changed =
        std::ranges::any_of(script, [](const DiffLine &l) { return l.tag != ' '; });
    if (!changed) return {};
    constexpr std::size_t kContext = 3;
    constexpr std::size_t kEdge = 20;  // 长新增段两侧各保留的行数
    const auto windows = Windows(script, kContext);
    std::string out;
    bool first_window = true;
    for (const auto &[wbegin, wend] : windows) {
        if (!first_window) out += "…\n";
        first_window = false;
        std::size_t i = wbegin;
        while (i < wend) {
            if (script[i].tag == '+') {
                std::size_t j = i;
                while (j < wend && script[j].tag == '+') ++j;
                const std::size_t len = j - i;
                const std::size_t keep_from = len > 2 * kEdge + 1 ? kEdge : len;
                const std::size_t keep_to = len > 2 * kEdge + 1 ? len - kEdge : len;
                for (std::size_t k = 0; k < len; ++k) {
                    if (k == keep_from) out += "…\n";
                    if (k >= keep_from && k < keep_to) continue;
                    out += std::format("{}:{}\n", script[i + k].new_no, script[i + k].text);
                }
                i = j;
                continue;
            }
            if (script[i].tag == '-') {
                out += std::format("-{}:{}\n", script[i].old_no, script[i].text);
            } else {
                out += std::format("{}:{}\n", script[i].new_no, script[i].text);
            }
            ++i;
        }
    }
    if (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

std::vector<std::size_t> SeenLinesFromBody(const std::string_view body) {
    std::vector<std::size_t> seen;
    for (std::string_view row : SplitLines(body)) {
        std::string_view t = row;
        if (!t.empty() && (t.front() == ' ' || t.front() == '*')) t.remove_prefix(1);
        std::size_t i = 0;
        while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
        if (i == 0 || i == t.size()) continue;
        std::size_t first = 0;
        const auto *digits = t.begin();
        std::from_chars(digits, digits + i, first);
        t = t.substr(i);
        std::size_t last = first;
        if (t.front() == '-') {
            t = t.substr(1);
            std::size_t j = 0;
            while (j < t.size() && t[j] >= '0' && t[j] <= '9') ++j;
            if (j == 0 || j == t.size()) continue;
            const auto *tail_digits = t.begin();
            std::from_chars(tail_digits, tail_digits + j, last);
            t = t.substr(j);
        }
        if (t.empty() || t.front() != ':') continue;
        if (first == 0 || last < first) continue;
        for (std::size_t k = first; k <= last; ++k) seen.push_back(k);
    }
    return seen;
}

}  // namespace thinking::edit
