// hashline 编辑流水线：解析 → 逐 section（绝对化路径、读文件、tag 校验 / Recovery /
// seen 守卫 / 内存应用）→ 全部通过后按序原子写 → 登记快照。错误文案面向模型，对齐
// oh-my-pi `patcher.rs`（apply_with_recovery / assert_seen_lines / mismatch）与 `recovery.rs`。
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>

#include "runtime/textfile/fs_ops.h"
#include "runtime/textfile/hashline.h"
#include "runtime/textfile/hashline_internal.h"
#include "runtime/textfile/jsonl.h"

namespace thinking::edit {

namespace {

constexpr std::size_t kRevealCap = 40;       // unseen 行回赠上限
constexpr std::size_t kRevealMaxCols = 512;  // 回赠行列上限
constexpr std::size_t kMismatchContext = 2;  // mismatch 回赠行上下文

constexpr std::string_view kWarnHeadTailDrift =
    "Applied a head/tail `PUT` despite a stale snapshot tag: head/tail position is "
    "content-independent, so the edit landed on the live file. Re-read before anchoring any "
    "other line.";
constexpr std::string_view kWarnRecoveryExternal =
    "Recovered from a stale file hash using a previous read snapshot (file changed externally "
    "between read and edit).";
constexpr std::string_view kWarnRecoverySession =
    "Recovered from a stale file hash using an earlier in-session snapshot (a prior edit in "
    "this session advanced the hash).";
constexpr std::string_view kWarnRecoveryRemap =
    "Recovered by remapping stale line anchors to unchanged current lines (file changed since "
    "the tagged read). Verify the rows below match your intent.";

struct Staged {
    std::string src;          // 绝对源路径
    std::string dest;         // MV 目标（空 = 无）
    bool write = false;       // 写 dest（有）否则 src
    bool remove_src = false;  // REM / MV：删除源文件
    std::string persisted;    // 落盘字节
    std::string lf_live;      // 编辑前 LF 文本（锚点所指版本的行号已重定位到它）
    std::string lf_after;
    ApplyResult applied;
    std::string new_tag;
    std::string response;  // 模型可读响应
    std::vector<std::size_t> response_seen;
    bool noop = false;
    bool rem = false;
};

// 一个 op 锚定的行（作者编号）：区间全部行；gap 的锚行。
[[nodiscard]] std::vector<std::size_t> AnchorsOf(const std::vector<Op> &ops) {
    std::vector<std::size_t> out;
    for (const Op &op : ops) {
        if (op.kind == Op::Kind::Rem || op.kind == Op::Kind::Mv) continue;
        if (op.span) {
            for (std::size_t l = op.start; l <= op.end; ++l) out.push_back(l);
        } else if (op.gap == Gap::Before || op.gap == Gap::After) {
            out.push_back(op.anchor);
        }
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

[[nodiscard]] bool HasAnchorScoped(const std::vector<Op> &ops) { return !AnchorsOf(ops).empty(); }

[[nodiscard]] std::vector<Op> LineOps(const FilePatch &section) {
    std::vector<Op> out;
    for (const Op &op : section.ops) {
        if (op.kind != Op::Kind::Rem && op.kind != Op::Kind::Mv) out.push_back(op);
    }
    return out;
}

[[nodiscard]] const Op *FileOpOf(const FilePatch &section) {
    for (const Op &op : section.ops) {
        if (op.kind == Op::Kind::Rem || op.kind == Op::Kind::Mv) return &op;
    }
    return nullptr;
}

[[nodiscard]] std::string Clip(std::string_view s, std::size_t max_chars) {
    return std::string(s.substr(0, std::min(s.size(), max_chars)));
}

// 行号列表 → "3, 5-7, 9"。
[[nodiscard]] std::string FormatRanges(const std::vector<std::size_t> &lines) {
    std::vector<std::size_t> sorted = lines;
    std::ranges::sort(sorted);
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    std::string out;
    for (std::size_t i = 0; i < sorted.size();) {
        std::size_t j = i;
        while (j + 1 < sorted.size() && sorted[j + 1] == sorted[j] + 1) ++j;
        if (!out.empty()) out += ", ";
        if (j == i)
            out += std::format("{}", sorted[i]);
        else
            out += std::format("{}-{}", sorted[i], sorted[j]);
        i = j + 1;
    }
    return out;
}

// ---- seen 守卫 ----

// 锚定的行不在该版本的 seen 内 → 错误文案（并把回赠的行并入 seen，使原样重试成功）。
[[nodiscard]] std::optional<std::string> UnseenMessage(const std::vector<std::size_t> &anchors,
                                                       const Snapshot &snapshot,
                                                       const std::string &path,
                                                       const std::string &tag) {
    if (snapshot.provenance != Provenance::Restricted) return std::nullopt;
    std::vector<std::size_t> unseen;
    for (const std::size_t l : anchors) {
        if (!snapshot.seen.contains(l)) unseen.push_back(l);
    }
    if (unseen.empty()) return std::nullopt;

    const std::vector<std::string_view> lines = SplitLines(snapshot.text);
    std::vector<std::size_t> revealed;
    std::string preview;
    bool truncated = unseen.size() > kRevealCap;
    for (std::size_t i = 0; i < unseen.size() && i < kRevealCap; ++i) {
        const std::size_t l = unseen[i];
        if (l < 1 || l > lines.size()) continue;  // 越界由 apply 报更好的错
        std::string_view text = lines[l - 1];
        if (text.size() > kRevealMaxCols) {
            preview += std::format("  {}:{}…\n", l, Clip(text, kRevealMaxCols));
            truncated = true;
            continue;
        }
        preview += std::format("  {}:{}\n", l, text);
        revealed.push_back(l);
    }
    if (!preview.empty()) preview.pop_back();
    // 只有完整回赠（全部 unseen 行、整列）才并入 seen——否则模型会把盲编辑拆成多次重试。
    if (!truncated) SnapshotStore::Instance().RecordSeenLines(path, tag, revealed);

    const std::string header = std::format(
        "Edit rejected for {}: this edit anchors to lines {} of {} that [{}#{}] never displayed "
        "(it showed a partial range, a search hit, or a folded summary).",
        path, FormatRanges(unseen), path, path, tag);
    if (preview.empty()) {
        return header +
               " Re-read them in full first with `read` (offset/limit), then re-issue the edit "
               "with the fresh [path#tag] header.";
    }
    if (truncated) {
        return std::format(
            "{} Preview of the actual file content at the first {} unseen line(s):\n{}\n"
            "The range exceeds the inline preview cap — re-read the remainder with `read` "
            "before re-issuing the edit.",
            header, revealed.size() + 1, preview);
    }
    return std::format(
        "{} Actual file content at those lines:\n{}\n"
        "Verify the content matches what you intend to touch, then re-issue the edit with the "
        "same [{}#{}] header — a straight retry now succeeds without a re-read. If the content "
        "does NOT match, fix your line numbers.",
        header, preview, path, tag);
}

// ---- Recovery ----

// previous → current 的未变动行映射（作者编号 → 现编号）。
[[nodiscard]] std::map<std::size_t, std::size_t> BuildLineMap(const std::string_view previous,
                                                              const std::string_view current) {
    std::map<std::size_t, std::size_t> map;
    for (const UnchangedRun &r : UnchangedRuns(previous, current)) {
        for (std::size_t k = 0; k < r.count; ++k) map[r.old + k] = r.new_no + k;
    }
    return map;
}

// ---- aimed_at_authored_lines（oh-my-pi recovery.rs）----
// 旧 tag 常与「无 tag 的现场视图」行号（grep -n / cat / 编译输出）搭配出现：此时重映射会把本
// 已现行的行号挪到错误的行，而邻域未变使上下文校验通过。启发式：若替换体在「作者所写行号处的
// 现行内容」上保留的份额远高于在重映射目标处保留的份额，判定行号本就是现行的 → 放弃重映射
// （走 mismatch 回赠现 tag）。代价是少数「新文本恰好像偏移处旧行」的合法重映射被多拒一次。

constexpr std::size_t kKeptShareBudget = 1u << 23;  // window 字符 × body 字符 的总预算
constexpr std::size_t kKeptShareMinChars = 8;       // 短行（空行 / closer / 单词）不作证据
constexpr double kAuthoredLinesFloor = 0.5;
constexpr double kAuthoredLinesMargin = 0.3;
constexpr std::size_t kSimilarityMaxLen = 256;  // 相似度比较的行截断长度（控成本）

[[nodiscard]] std::string_view Trimmed(std::string_view s) { return internal::Trim(s); }

[[nodiscard]] bool Identifies(const std::string_view line) {
    return Trimmed(line).size() >= kKeptShareMinChars;
}

// 字符级相似度：1 - 编辑距离 / 较长者长度（oh-my-pi fuzzy::similarity 的朴素替代）。
[[nodiscard]] double Similarity(std::string_view a, std::string_view b) {
    a = a.substr(0, kSimilarityMaxLen);
    b = b.substr(0, kSimilarityMaxLen);
    if (a.empty() || b.empty()) return a.empty() && b.empty() ? 1.0 : 0.0;
    std::vector<std::size_t> prev(b.size() + 1), cur(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j) prev[j] = j;
    for (std::size_t i = 1; i <= a.size(); ++i) {
        cur[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t sub = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            cur[j] = std::min({sub, prev[j] + 1, cur[j - 1] + 1});
        }
        std::swap(prev, cur);
    }
    const double longest = static_cast<double>(std::max(a.size(), b.size()));
    return 1.0 - static_cast<double>(prev[b.size()]) / longest;
}

// body 在 window 上保留的份额：每个可识别的 window 行取其与 body 各行相似度的最大值
//（逐字相同记 1），其它行记 0，再除以 window 长度。超预算 → nullopt（放弃判定）。
[[nodiscard]] std::optional<double> KeptShare(const std::vector<std::string_view> &window,
                                              const std::vector<std::string_view> &body,
                                              std::size_t *budget) {
    std::size_t window_chars = 0;
    std::size_t body_chars = 0;
    for (const std::string_view w : window) window_chars += Trimmed(w).size();
    for (const std::string_view b : body) body_chars += b.size();
    const std::size_t cost = window_chars * body_chars;
    if (window.empty() || cost > *budget) return std::nullopt;
    *budget -= cost;
    double total = 0.0;
    for (const std::string_view w : window) {
        const std::string_view line = Trimmed(w);
        if (!Identifies(line)) continue;
        double best = 0.0;
        for (const std::string_view b : body) {
            if (b == line) {
                best = 1.0;
                break;
            }
            best = std::max(best, Similarity(line, b));
        }
        total += best;
    }
    return total / static_cast<double>(window.size());
}

// 替换体是否更像「为作者所写行号处的现行内容」而写。
[[nodiscard]] bool AimedAtAuthoredLines(const std::string_view live, const std::vector<Op> &ops,
                                        const std::ptrdiff_t offset) {
    const std::vector<std::string_view> lines = SplitLines(live);
    const auto window = [&](const std::size_t start, const std::size_t end,
                            const std::ptrdiff_t shift) {
        std::vector<std::string_view> out;
        for (std::size_t l = start; l <= end; ++l) {
            const auto idx = static_cast<std::ptrdiff_t>(l) + shift - 1;
            out.push_back(idx >= 0 && static_cast<std::size_t>(idx) < lines.size()
                              ? lines[static_cast<std::size_t>(idx)]
                              : std::string_view());
        }
        return out;
    };
    std::size_t budget = kKeptShareBudget;
    for (const Op &op : ops) {
        if (op.kind != Op::Kind::Put || !op.span) continue;
        std::vector<std::string_view> body;
        for (const std::string &row : op.body) {
            if (!Trimmed(row).empty()) body.push_back(Trimmed(row));
        }
        if (body.empty()) continue;
        const std::vector<std::string_view> target = window(op.start, op.end, offset);
        if (std::ranges::none_of(target, Identifies)) continue;
        const auto kept = KeptShare(window(op.start, op.end, 0), body, &budget);
        if (!kept) return false;
        if (*kept < kAuthoredLinesFloor) continue;
        const auto target_kept = KeptShare(target, body, &budget);
        if (!target_kept) return false;
        if (*kept > *target_kept + kAuthoredLinesMargin) return true;
    }
    return false;
}

// 把 stale 锚点经未变动行映射重定位；任一锚行被改动 / 上下文未保留 / 偏移不一致 /
// 行号疑似本就现行 → nullopt。
[[nodiscard]] std::optional<std::vector<Op>> TryRemap(const std::string_view previous,
                                                      const std::string_view live,
                                                      const std::vector<Op> &ops,
                                                      std::vector<std::string> *warnings) {
    const std::map<std::size_t, std::size_t> map = BuildLineMap(previous, live);
    const std::size_t n = SplitLines(previous).size();
    std::vector<Op> remapped = ops;
    std::optional<std::ptrdiff_t> offset;
    for (Op &op : remapped) {
        if (op.span) {
            const auto first = map.find(op.start);
            if (first == map.end()) return std::nullopt;
            for (std::size_t l = op.start; l <= op.end; ++l) {
                const auto it = map.find(l);
                if (it == map.end() || it->second != first->second + (l - op.start)) {
                    return std::nullopt;  // 区间内有行被改动
                }
            }
            op.end = map.at(op.end);
            op.start = first->second;
        } else if (op.gap == Gap::Before || op.gap == Gap::After) {
            const auto it = map.find(op.anchor);
            if (it == map.end()) return std::nullopt;
            op.anchor = it->second;
        }
    }
    // 上下文校验：每段连续锚行 [a..b] 至少一侧紧邻行也未变动且偏移一致（排除重复行的巧合匹配）；
    // 并要求整份 patch 的偏移一致（oh-my-pi remap_edits）。
    const std::vector<std::size_t> anchors = AnchorsOf(ops);
    for (std::size_t i = 0; i < anchors.size();) {
        std::size_t j = i;
        while (j + 1 < anchors.size() && anchors[j + 1] == anchors[j] + 1) ++j;
        const std::size_t a = anchors[i];
        const std::size_t b = anchors[j];
        const std::size_t mapped_a = map.at(a);
        const std::size_t mapped_b = map.at(b);
        const auto before = map.find(a - 1);
        const auto after = map.find(b + 1);
        const bool before_ok = a > 1 && before != map.end() && before->second == mapped_a - 1;
        const bool after_ok = b < n && after != map.end() && after->second == mapped_b + 1;
        if (!before_ok && !after_ok && (a > 1 || b < n)) return std::nullopt;
        for (std::size_t l = a; l <= b; ++l) {
            const auto off =
                static_cast<std::ptrdiff_t>(map.at(l)) - static_cast<std::ptrdiff_t>(l);
            if (offset && *offset != off) return std::nullopt;
            offset = off;
        }
        i = j + 1;
    }
    // 锚点平移过（非零偏移）→ 行号已被重映射；零偏移（如外部追加写）由调用方按来源标注。
    if (offset && *offset != 0) {
        if (AimedAtAuthoredLines(live, ops, *offset)) return std::nullopt;
        internal::AddWarning(warnings, kWarnRecoveryRemap);
    }
    return remapped;
}

// 一行在现文件里的位置：未变动 / 被改写（最近的行）/ 被删除（两侧未变动行之间）。
struct Relocation {
    enum class Kind { Exact, Changed, Removed };
    Kind kind = Kind::Exact;
    std::size_t line = 0;
};

[[nodiscard]] std::vector<Relocation> RelocateLines(const std::string_view previous,
                                                    const std::string_view live,
                                                    const std::vector<std::size_t> &lines) {
    const std::vector<UnchangedRun> runs = UnchangedRuns(previous, live);
    const auto line_count = static_cast<std::ptrdiff_t>(SplitLines(live).size());
    std::vector<Relocation> out;
    for (const std::size_t line : lines) {
        if (line == 0) {
            out.push_back({Relocation::Kind::Exact, 0});
            continue;
        }
        std::size_t idx = 0;
        while (idx < runs.size() && runs[idx].old + runs[idx].count <= line) ++idx;
        const UnchangedRun *next = idx < runs.size() ? &runs[idx] : nullptr;
        if (next != nullptr && next->old <= line) {
            out.push_back({Relocation::Kind::Exact, next->new_no + (line - next->old)});
            continue;
        }
        const UnchangedRun *above = idx > 0 ? &runs[idx - 1] : nullptr;
        const UnchangedRun *nearest = nullptr;
        if (above != nullptr && next != nullptr) {
            const std::size_t gap_above = line - (above->old + above->count - 1);
            const std::size_t gap_below = next->old - line;
            nearest = gap_above > gap_below ? next : above;
        } else {
            nearest = above != nullptr ? above : next;
        }
        if (nearest == nullptr) {
            out.push_back({Relocation::Kind::Changed, line});
            continue;
        }
        const auto offset = static_cast<std::ptrdiff_t>(nearest->new_no) -
                            static_cast<std::ptrdiff_t>(nearest->old);
        ptrdiff_t lo = above != nullptr ? static_cast<ptrdiff_t>(above->new_no + above->count) : 1;
        ptrdiff_t hi = next != nullptr ? static_cast<ptrdiff_t>(next->new_no) - 1 : line_count;
        const bool removed = lo > hi;
        if (removed) std::swap(lo, hi);
        ptrdiff_t estimate = static_cast<ptrdiff_t>(line) + offset;
        estimate = std::clamp(estimate, lo, hi);
        estimate = std::clamp(estimate, ptrdiff_t{1}, std::max<ptrdiff_t>(line_count, 1));
        out.push_back({removed ? Relocation::Kind::Removed : Relocation::Kind::Changed,
                       static_cast<std::size_t>(estimate)});
    }
    return out;
}

// ---- mismatch 回赠 ----

[[nodiscard]] std::vector<std::string> ContextRows(std::vector<std::size_t> centers,
                                                   const std::vector<std::size_t> &anchor_lines,
                                                   const std::set<std::size_t> &withheld,
                                                   const std::vector<std::string_view> &file_lines,
                                                   std::vector<std::size_t> *displayed) {
    std::set<std::size_t> show;
    // 回赠行以锚点现位置 + 被改写/删除锚点的最近行为中心。
    for (const std::size_t l : centers) {
        if (l < 1 || l > file_lines.size() || withheld.contains(l)) continue;
        for (std::size_t k = l > kMismatchContext ? l - kMismatchContext : 1;
             k <= std::min(l + kMismatchContext, file_lines.size()); ++k) {
            if (!withheld.contains(k)) show.insert(k);
        }
    }
    std::vector<std::string> rows;
    std::optional<std::size_t> prev;
    const std::set<std::size_t> marked(anchor_lines.begin(), anchor_lines.end());
    for (const std::size_t l : show) {
        if (prev && l > *prev + 1) rows.emplace_back("...");
        prev = l;
        rows.push_back(std::format("{}{}:{}",
                                   marked.contains(l) && !withheld.contains(l) ? "*" : " ", l,
                                   file_lines[l - 1]));
        displayed->push_back(l);
    }
    return rows;
}

[[nodiscard]] std::string CurrentTagAdvice(const std::string &actual, const bool offer_resend) {
    if (offer_resend) {
        return std::format(
            "The current file hashes to #{}. If the rows below are the ones you mean, resend the "
            "edit under #{}; otherwise re-read the file with `read` and copy its [path#tag] "
            "header verbatim.",
            actual, actual);
    }
    return std::format(
        "The current file hashes to #{}. Re-read the file with `read` and copy its [path#tag] "
        "header verbatim.",
        actual);
}

// tag 不匹配且无法恢复时的拒绝文案；回赠锚点附近 ±2 行（这些行登记为现 tag 的 seen，
// 模型可直接换头重发）。
[[nodiscard]] std::string MismatchMessage(const FilePatch &section, const std::string &src,
                                          const std::string_view lf_live,
                                          const std::string &live_tag,
                                          const std::vector<std::size_t> &anchors,
                                          const std::optional<Snapshot> &previous,
                                          SnapshotStore *store) {
    const std::vector<std::string_view> file_lines = SplitLines(lf_live);
    std::vector<std::size_t> anchor_lines;
    std::vector<std::pair<std::size_t, std::size_t>> moved;
    std::vector<std::pair<std::size_t, std::size_t>> changed;
    std::vector<std::pair<std::size_t, std::size_t>> removed;
    std::set<std::size_t> withheld;
    if (previous) {
        const std::vector<Relocation> reloc = RelocateLines(previous->text, lf_live, anchors);
        for (std::size_t i = 0; i < anchors.size(); ++i) {
            const std::size_t old = anchors[i];
            const Relocation &r = reloc[i];
            switch (r.kind) {
                case Relocation::Kind::Exact:
                    anchor_lines.push_back(r.line);
                    if (r.line != old) {
                        moved.emplace_back(old, r.line);
                        withheld.insert(old);
                    }
                    break;
                case Relocation::Kind::Changed:
                    changed.emplace_back(old, r.line);
                    if (r.line != old) withheld.insert(old);
                    break;
                case Relocation::Kind::Removed:
                    removed.emplace_back(old, r.line);
                    withheld.insert(old);
                    break;
            }
        }
    } else {
        anchor_lines = anchors;
    }
    std::ranges::sort(anchor_lines);
    anchor_lines.erase(std::unique(anchor_lines.begin(), anchor_lines.end()), anchor_lines.end());
    for (const std::size_t l : anchor_lines) withheld.erase(l);

    std::vector<std::string> origins;
    for (const std::string &p : store->PathsWithHash(section.tag)) {
        if (p != src) origins.push_back(p);
    }
    const bool hash_recognized =
        previous.has_value() || (origins.empty() && store->IssuedHash(src, section.tag));

    std::vector<std::size_t> displayed;
    std::vector<std::size_t> centers = anchor_lines;
    for (const auto &[o, n] : changed) centers.push_back(n);
    for (const auto &[o, n] : removed) centers.push_back(n);
    const std::vector<std::string> context =
        ContextRows(std::move(centers), anchor_lines, withheld, file_lines, &displayed);
    const bool offer_resend = !context.empty() && origins.empty();
    // 回赠行即「看过」：登记到现 tag 的版本（已存在则并入）。
    // 回赠行登记为现 tag 的 seen，用的是本次已读的内容（与 lf_live 同一份，无读取时序差）。
    if (!displayed.empty()) store->RecordText(src, lf_live, displayed);

    std::vector<std::string> lines;
    if (hash_recognized) {
        lines.push_back(
            std::format("Edit rejected for {}: file changed between read and edit.", src));
        if (previous) {
            lines.push_back(std::format(
                "Section is bound to #{}, but the current file hashes to #{}. If a prior edit in "
                "this session modified this file, copy the [path#newhash] header from that edit's "
                "response{}; otherwise re-read the file with `read` to refresh the tag before "
                "retrying.",
                section.tag, live_tag,
                offer_resend ? std::format(", or resend the edit under #{} if the rows below are "
                                           "the ones you mean",
                                           live_tag)
                             : std::string()));
        } else {
            lines.push_back(CurrentTagAdvice(live_tag, offer_resend));
        }
        if (!moved.empty()) {
            std::string moves;
            for (const auto &[o, n] : moved) {
                if (!moves.empty()) moves += ", ";
                moves += std::format("{}→{}", o, n);
            }
            lines.push_back(std::format(
                "Lines moved since #{}: {}. The rows below use the current numbers; anchors at "
                "the old numbers now name other lines.",
                section.tag, moves));
        }
        auto estimates = [&](std::string_view label,
                             const std::vector<std::pair<std::size_t, std::size_t>> &v) {
            if (v.empty()) return;
            std::vector<std::size_t> olds;
            std::vector<std::size_t> nears;
            for (const auto &[o, n] : v) {
                olds.push_back(o);
                nears.push_back(n);
            }
            std::ranges::sort(olds);
            olds.erase(std::unique(olds.begin(), olds.end()), olds.end());
            std::ranges::sort(nears);
            nears.erase(std::unique(nears.begin(), nears.end()), nears.end());
            lines.push_back(std::format(
                "{} since #{}: line {} (nearest current row {}). Check what now stands there "
                "before anchoring an edit on it.",
                label, section.tag, FormatRanges(olds), FormatRanges(nears)));
        };
        estimates("Changed", changed);
        estimates("Removed", removed);
    } else {
        lines.push_back(std::format("Edit rejected for {}: hash #{} is not from this session.", src,
                                    section.tag));
        for (const std::string &origin : origins) {
            lines.push_back(
                std::format("Hash #{} was issued in this session for {}.", section.tag, origin));
        }
        lines.push_back(CurrentTagAdvice(live_tag, offer_resend));
    }
    if (!context.empty()) {
        lines.emplace_back();
        lines.insert(lines.end(), context.begin(), context.end());
    }
    std::string out;
    for (const std::string &l : lines) {
        if (!out.empty()) out += '\n';
        out += l;
    }
    return out;
}

// ---- 单 section 处理 ----

struct SectionOutcome {
    Staged staged;
    std::vector<std::size_t> seen_rows;  // 响应里展示的行（新编号）
};

// 写围栏：路径须落在某个 root 之内（root === "/" 时一切绝对路径）。
[[nodiscard]] bool Under(std::string_view path, const std::vector<std::string> &roots) {
    return std::ranges::any_of(roots, [&](const std::string &root) {
        if (root == "/") return path.starts_with("/");
        return path == root || path.starts_with(root + "/");
    });
}

[[nodiscard]] std::string DenialMessage(const std::string &path,
                                        const std::vector<std::string> &roots) {
    std::string out = "[sandbox: file access denied under sandbox mode]\nTarget: " + path +
                      "\nAuthorized write roots (writes must stay inside these):";
    for (const std::string &root : roots) out += "\n- " + root;
    out += "\n(Read-only tools are unrestricted; only writes are fenced.)";
    return out;
}

[[nodiscard]] std::expected<SectionOutcome, std::string> ProcessSection(
    const FilePatch &section, Registers *regs, const std::vector<std::string> *writable_roots,
    std::set<std::string> *touched) {
    SnapshotStore &store = SnapshotStore::Instance();
    auto abs = [](const std::string &p) -> std::expected<std::string, std::string> {
        auto r = fs::AbsolutePath(p);
        if (!r) return std::unexpected(std::format("resolve path {}: {}", p, r.error()));
        return *r;
    };
    auto src_res = abs(section.path);
    if (!src_res) return std::unexpected(src_res.error());
    std::string src = *src_res;

    auto raw_opt = internal::ReadRaw(src);
    if (!raw_opt) {
        // 路径写错但 tag 在本会话只铸给过一个文件、且 basename 一致 → 按 tag 重绑定
        // （oh-my-pi recover_target 语义；basename 不同视为另一个文件，不重绑）。
        const std::vector<std::string> origins = store.PathsWithHash(section.tag);
        const auto basename = [](const std::string &p) {
            return std::filesystem::path(p).filename().string();
        };
        if (origins.size() == 1 && basename(origins.front()) == basename(section.path)) {
            src = origins.front();
            raw_opt = internal::ReadRaw(src);
        }
        if (!raw_opt) {
            return std::unexpected(std::format(
                "File not found: {}. Use the write tool to create new files; to edit an existing "
                "file, copy its exact `[path#tag]` header from `read`.",
                section.path));
        }
    }
    const std::string raw = std::move(*raw_opt);
    // 写围栏按解析后的真实目标（含重绑定）判定：JS 侧对 patch 字面路径的检查不能替代。
    if (writable_roots != nullptr && !Under(src, *writable_roots)) {
        return std::unexpected(DenialMessage(src, *writable_roots));
    }
    // 同一 patch 内多个 section 解析到同一文件（`a.ts` 与 `./a.ts`、symlink、重绑定、MV 目标
    // 与另一 section 源相同）→ 后者会静默覆盖前者（丢失更新），拒收。
    if (!touched->insert(src).second) {
        return std::unexpected(std::format(
            "multiple sections in this patch resolve to the same file {}; merge their hunks "
            "under one [path#tag] header",
            src));
    }

    const Op *file_op = FileOpOf(section);
    const std::string lf_live = NormalizeToLf(raw);
    const std::string live_tag = TagOfRawFile(raw);
    const std::optional<Snapshot> stored = store.ByHash(src, section.tag);
    if (file_op && file_op->kind == Op::Kind::Rem) {
        // 裸 REM 无内容编辑可依，tag 是模型看过该文件的唯一证据：必须现行。
        if (section.tag != live_tag) {
            return std::unexpected(
                MismatchMessage(section, src, lf_live, live_tag, {}, stored, &store));
        }
        Staged s;
        s.src = src;
        s.remove_src = true;
        s.rem = true;
        s.response = std::format("Deleted {}", src);
        SectionOutcome out;
        out.staged = std::move(s);
        return out;
    }

    const bool crlf = DetectCrlf(raw);
    const bool bom = HasBom(raw);
    const std::vector<Op> line_ops = LineOps(section);
    const std::vector<std::size_t> anchors = AnchorsOf(line_ops);
    std::vector<std::string> warnings;

    std::vector<Op> apply_ops = line_ops;
    if (section.tag == live_tag) {
        // 现行 tag：锚定的行必须是该版本真正展示过的。
        // tag 只哈希内容：与本会话读过的另一文件内容相同的文件会「命中」它从未持有的 tag；
        // 本路径从未铸造过该 tag 时，头多半指向了错误的文件（兄弟 checkout / 复制的夹具）。
        if (!store.IssuedHash(src, section.tag)) {
            std::vector<std::string> origins;
            for (const std::string &p : store.PathsWithHash(section.tag)) {
                if (p != src) origins.push_back(p);
            }
            if (!origins.empty()) {
                return std::unexpected(std::format(
                    "Edit rejected for {}: hash #{} matches this file's content but was issued in "
                    "this session for {} — the header most likely names the wrong file. Read the "
                    "file you mean and copy its [path#tag] header.",
                    src, section.tag, internal::Join(origins, ", ")));
            }
        }
        if (stored) {
            if (auto msg = UnseenMessage(anchors, *stored, src, section.tag)) {
                return std::unexpected(*msg);
            }
        }
    } else if (line_ops.empty()) {
        // 裸 MV 无内容编辑可依，tag 是模型看过该文件的唯一证据：必须现行。
        return std::unexpected(
            MismatchMessage(section, src, lf_live, live_tag, anchors, stored, &store));
    } else if (!HasAnchorScoped(line_ops)) {
        // 仅头/尾插入：位置与内容无关，只要 tag 是本会话为该文件铸造过就直接落到现文件。
        if (!stored) {
            return std::unexpected(
                MismatchMessage(section, src, lf_live, live_tag, anchors, stored, &store));
        }
        internal::AddWarning(&warnings, kWarnHeadTailDrift);
    } else {
        if (!stored) {
            return std::unexpected(
                MismatchMessage(section, src, lf_live, live_tag, anchors, stored, &store));
        }
        auto remapped = TryRemap(stored->text, lf_live, line_ops, &warnings);
        if (!remapped) {
            return std::unexpected(
                MismatchMessage(section, src, lf_live, live_tag, anchors, stored, &store));
        }
        // 过期 tag 仍指它那次 read 展示过的内容：锚点在快照 seen 之外同样回赠。
        if (auto msg = UnseenMessage(anchors, *stored, src, section.tag)) {
            return std::unexpected(*msg);
        }
        // 行号被重映射时只报 remap；零偏移时按来源区分「外部写」与「会话内编辑」。
        if (std::find(warnings.begin(), warnings.end(), std::string(kWarnRecoveryRemap)) ==
            warnings.end()) {
            const auto head = store.Head(src);
            internal::AddWarning(&warnings, head && head->text == stored->text
                                                ? kWarnRecoveryExternal
                                                : kWarnRecoverySession);
        }
        apply_ops = std::move(*remapped);
    }

    auto applied = Apply(lf_live, apply_ops, regs);
    if (!applied) {
        return std::unexpected(std::format("edit apply failed {}: {}", src, applied.error()));
    }
    for (const std::string &w : applied->warnings) internal::AddWarning(&warnings, w);

    Staged s;
    s.src = src;
    s.lf_live = lf_live;
    s.lf_after = applied->text;
    s.applied = *applied;
    s.new_tag = Tag(applied->text);
    s.write = true;
    std::string header_path = src;
    if (file_op && file_op->kind == Op::Kind::Mv) {
        auto dest_res = abs(file_op->dest);
        if (!dest_res) return std::unexpected(dest_res.error());
        if (*dest_res == src) {
            return std::unexpected(std::format(
                "`MV {}` names the file being edited; the destination must differ", file_op->dest));
        }
        if (writable_roots != nullptr && !Under(*dest_res, *writable_roots)) {
            return std::unexpected(DenialMessage(*dest_res, *writable_roots));
        }
        if (!touched->insert(*dest_res).second) {
            return std::unexpected(std::format(
                "multiple sections in this patch resolve to the same file {} (an `MV` destination "
                "collides with another section); issue the move on its own",
                *dest_res));
        }
        s.dest = *dest_res;
        s.remove_src = true;
        header_path = s.dest;
        // 目标父目录推迟到落盘阶段创建（其它 section 校验失败时不留空目录）。
    }
    s.persisted = Persist(applied->text, crlf, bom);

    std::string rows;
    if (applied->text == lf_live && s.dest.empty()) {
        s.noop = true;
        s.write = false;  // 不重写相同字节（避免 mtime 变化触发 watcher / 重建）
        s.persisted = raw;
        rows = "(no changes — the targeted lines already match the body; nothing was written)";
    } else {
        rows = CompactPreview(lf_live, *applied);
    }
    std::string response = std::format("[{}#{}]\n", header_path, s.new_tag);
    if (!s.dest.empty()) response += std::format("Moved to {}\n", s.dest);
    response += rows;
    if (!warnings.empty()) {
        response += "\n\nWarnings:\n";
        response += internal::Join(warnings, "\n");
    }
    s.response = response;
    SectionOutcome out;
    out.staged = std::move(s);
    out.seen_rows = SeenLinesFromBody(rows);
    return out;
}

}  // namespace

std::expected<PatchResult, std::string> EditPatch(const std::string_view patch,
                                                  const std::vector<std::string> *writable_roots) {
    auto parsed = ParsePatch(patch);
    if (!parsed) {
        return std::unexpected(
            std::format("patch line {}: {}", parsed.error().line, parsed.error().message));
    }
    SnapshotStore &store = SnapshotStore::Instance();
    Registers regs = store.Clipboard();
    regs.erase("");  // 匿名寄存器单次 patch 内有效

    // 阶段一：全部 section 在内存里校验 / 应用；任一失败不落盘（寄存器亦不提交）。
    std::vector<SectionOutcome> outcomes;
    outcomes.reserve(parsed->files.size());
    std::set<std::string> touched;  // 解析后的绝对路径（src / dest）去重
    for (const FilePatch &section : parsed->files) {
        auto out = ProcessSection(section, &regs, writable_roots, &touched);
        if (!out) return std::unexpected(out.error());
        outcomes.push_back(std::move(*out));
    }

    // 阶段二：按序落盘（原子写 / 删除 / 移动）。
    for (const SectionOutcome &out : outcomes) {
        const Staged &s = out.staged;
        if (s.write) {
            const std::string target = s.dest.empty() ? s.src : s.dest;
            const std::filesystem::path parent = std::filesystem::path(target).parent_path();
            if (!parent.empty()) {
                if (auto c = fs::CreateDir(parent.string()); !c) {
                    return std::unexpected(
                        std::format("edit mkdir failed {}: {}", parent.string(), c.error()));
                }
            }
            if (auto w = jsonl::WriteAtomic(
                    target, std::span<const char>(s.persisted.data(), s.persisted.size()));
                !w) {
                return std::unexpected(std::format("edit write failed {}: {}", target, w.error()));
            }
        }
        if (s.remove_src) {
            if (auto r = fs::Remove(s.src); !r) {
                return std::unexpected(std::format("edit remove failed {}: {}", s.src, r.error()));
            }
        }
    }

    // 阶段三：登记快照 / 寄存器。
    PatchResult result;
    for (const SectionOutcome &out : outcomes) {
        const Staged &s = out.staged;
        if (s.rem) {
            store.Invalidate(s.src);
        } else if (!s.noop) {
            const std::string key = s.dest.empty() ? s.src : s.dest;
            if (!s.dest.empty()) {
                store.Relocate(s.src, s.dest);
                store.Invalidate(s.src);
            }
            const std::string tag = store.RecordEdit(key, s.lf_live, s.lf_after, s.applied);
            store.RecordSeenLines(key, tag, out.seen_rows);
        }
        result.files.push_back({s.dest.empty() ? s.src : s.dest, s.new_tag, s.response, !s.noop});
    }
    for (const FileResult &f : result.files) {
        if (!result.text.empty()) result.text += "\n\n";
        result.text += f.text;
    }
    store.SetClipboard(std::move(regs));
    return result;
}

std::expected<PatchResult, std::string> EditPatch(const std::string_view patch) {
    return EditPatch(patch, nullptr);
}

}  // namespace thinking::edit
