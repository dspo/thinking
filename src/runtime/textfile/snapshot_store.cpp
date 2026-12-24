// hashline 快照库（进程局部、有界、线程安全）。记录 Read/Write/Grep 展示过的文件版本
// （全文 + tag + seen 行号集合），为 seen 守卫、stale 锚点 Recovery 与 mismatch 回赠行提供
// 出处。语义对齐 oh-my-pi `crates/edit/src/store.rs`（Record / record_edit / seen 承接）。
// 文本形状契约（无损）：库内全文一律 NormalizeToLf(raw)——以 '\n' 结尾 ⇔ 末行换行终止；
// Record 由引擎自己读盘，RecordWritten 传写入的完整内容，编辑侧传 NormalizeToLf(raw)。
#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "runtime/textfile/hashline.h"
#include "runtime/textfile/hashline_internal.h"

namespace thinking::edit {

namespace {

constexpr std::size_t kMaxPaths = 64;        // LRU 淘汰的路径数
constexpr std::size_t kMaxVersions = 8;      // 每路径保留的版本数
constexpr std::size_t kMaxIssuedTags = 256;  // 每路径「曾铸造」tag 记忆数

struct PathHistory {
    std::vector<Snapshot> versions;  // front = 最新
    std::deque<std::string> issued_order;
    std::set<std::string> issued;
    std::uint64_t touched = 0;
};

// 号与内容都未变的新行（origin[i] == i），1 起始。
[[nodiscard]] std::vector<std::size_t> UnshiftedLines(const ApplyResult &origin) {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < origin.line_origin.size(); ++i) {
        if (origin.line_origin[i] == i) out.push_back(i + 1);
    }
    return out;
}

}  // namespace

struct SnapshotStore::Impl {
    std::mutex mu;
    std::map<std::string, PathHistory> paths;
    Registers regs;
    std::uint64_t clock = 0;

    // 触达路径（LRU 时钟）并返回其历史。
    PathHistory &Touch(const std::string &path) {
        ++clock;
        PathHistory &h = paths[path];
        h.touched = clock;
        return h;
    }

    static void Issue(PathHistory *h, const std::string &tag) {
        if (h->issued.insert(tag).second) {
            h->issued_order.push_back(tag);
            while (h->issued_order.size() > kMaxIssuedTags) {
                h->issued.erase(h->issued_order.front());
                h->issued_order.pop_front();
            }
        }
    }

    void Evict() {
        while (paths.size() > kMaxPaths) {
            const auto oldest = std::min_element(
                paths.begin(), paths.end(),
                [](const auto &a, const auto &b) { return a.second.touched < b.second.touched; });
            paths.erase(oldest);
        }
    }

    // 插入或前移一个版本；按新旧出处合并 seen / carried。
    static void Put(PathHistory *h, Snapshot snap) {
        const auto it = std::find_if(
            h->versions.begin(), h->versions.end(),
            [&](const Snapshot &s) { return s.tag == snap.tag && s.text == snap.text; });
        if (it == h->versions.end()) {
            h->versions.insert(h->versions.begin(), std::move(snap));
            if (h->versions.size() > kMaxVersions) h->versions.resize(kMaxVersions);
            return;
        }
        Snapshot merged = *it;
        MergeInto(&merged, snap);
        h->versions.erase(it);
        h->versions.insert(h->versions.begin(), std::move(merged));
    }

    // 把 `incoming` 的出处并入 `into`：Authored 不被收窄；Restricted 并入 seen（并带上暂存
    // 承接行）；None 遇 Restricted 输入则变为 Restricted（承接行一并并入）；None 遇 None 保持。
    static void MergeInto(Snapshot *into, const Snapshot &incoming) {
        if (into->provenance == Provenance::Authored) return;
        if (into->provenance == Provenance::None && incoming.provenance == Provenance::None) {
            into->carried.insert(into->carried.end(), incoming.carried.begin(),
                                 incoming.carried.end());
            std::ranges::sort(into->carried);
            into->carried.erase(std::unique(into->carried.begin(), into->carried.end()),
                                into->carried.end());
            return;
        }
        if (incoming.provenance == Provenance::Authored) {
            into->provenance = Provenance::Authored;
            into->seen.clear();
            into->carried.clear();
            return;
        }
        if (incoming.provenance == Provenance::Restricted) {
            into->provenance = Provenance::Restricted;
            into->seen.insert(incoming.seen.begin(), incoming.seen.end());
            into->seen.insert(into->carried.begin(), into->carried.end());
            into->carried.clear();
        }
    }
};

namespace {
thread_local SnapshotStore *t_active = nullptr;
}  // namespace

SnapshotStore &SnapshotStore::Instance() {
    static SnapshotStore store;
    return store;
}

std::unique_ptr<SnapshotStore> SnapshotStore::Create() {
    return std::make_unique<SnapshotStore>();
}

SnapshotStore &SnapshotStore::Current() {
    return t_active != nullptr ? *t_active : Instance();
}

SnapshotStore *SnapshotStore::Active() { return t_active; }

SnapshotStore::Scope::Scope(SnapshotStore *store) : m_previous(t_active) { t_active = store; }

SnapshotStore::Scope::~Scope() { t_active = m_previous; }

void SnapshotStore::RememberIssued(const std::string &path, std::string_view tag) {
    if (path.empty() || tag.empty()) return;
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    PathHistory *h = &impl.Touch(path);
    Impl::Issue(h, std::string(tag));
    impl.Evict();
}

SnapshotStore::Impl &SnapshotStore::ImplRef() {
    static Impl impl;
    return impl;
}

void SnapshotStore::Reset() {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    impl.paths.clear();
    impl.regs.clear();
    impl.clock = 0;
}

std::optional<std::string> SnapshotStore::Record(const std::string &path,
                                                 const std::vector<std::size_t> &seen) {
    const auto raw = internal::ReadRaw(path);
    if (!raw) return std::nullopt;
    return RecordText(path, NormalizeToLf(*raw), seen);
}

std::string SnapshotStore::RecordText(const std::string &path, const std::string_view lf_text,
                                      const std::vector<std::size_t> &seen) {
    Snapshot snap;
    snap.text = std::string(lf_text);
    snap.tag = Tag(snap.text);
    if (!seen.empty()) {
        snap.provenance = Provenance::Restricted;
        snap.seen.insert(seen.begin(), seen.end());
    }
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    PathHistory *h = &impl.Touch(path);
    Impl::Put(h, std::move(snap));
    std::string tag = h->versions.front().tag;
    Impl::Issue(h, tag);
    impl.Evict();
    return tag;
}

std::string SnapshotStore::RecordWritten(const std::string &path, const std::string_view content) {
    Snapshot snap;
    snap.text = NormalizeToLf(content);
    snap.tag = Tag(snap.text);
    snap.provenance = Provenance::Authored;
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    PathHistory *h = &impl.Touch(path);
    Impl::Put(h, std::move(snap));
    std::string tag = h->versions.front().tag;
    Impl::Issue(h, tag);
    impl.Evict();
    return tag;
}

std::string SnapshotStore::RecordEdit(const std::string &path, const std::string_view before,
                                      const std::string_view after, const ApplyResult &origin) {
    Snapshot snap;
    snap.text = NormalizeToLf(after);
    snap.tag = Tag(snap.text);
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    PathHistory *h = &impl.Touch(path);
    // before 版本（按内容匹配）的出处决定承接。
    const Snapshot *parent = nullptr;
    for (const Snapshot &s : h->versions) {
        if (s.text == before) {
            parent = &s;
            break;
        }
    }
    if (parent != nullptr) {
        snap.provenance = parent->provenance;
        if (parent->provenance == Provenance::Restricted) {
            // 号与内容都未变（origin[i] == i）且父版本见过的行承接。
            for (std::size_t i = 0; i < origin.line_origin.size(); ++i) {
                if (origin.line_origin[i] == i && parent->seen.contains(i + 1)) {
                    snap.seen.insert(i + 1);
                }
            }
        } else if (parent->provenance == Provenance::None) {
            // 不设限的父本：号与内容都未变的行全部暂存为承接行，版本转为 Restricted 时并入。
            snap.carried = UnshiftedLines(origin);
        }
    } else {
        // 无留存父版本：视作不设限父本（oh-my-pi：every such line carries）。
        snap.carried = UnshiftedLines(origin);
    }
    Impl::Put(h, std::move(snap));
    std::string tag = h->versions.front().tag;
    Impl::Issue(h, tag);
    impl.Evict();
    return tag;
}

void SnapshotStore::RecordSeenLines(const std::string &path, const std::string &tag,
                                    const std::vector<std::size_t> &lines) {
    if (lines.empty()) return;
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    const auto it = impl.paths.find(path);
    if (it == impl.paths.end()) return;
    PathHistory &h = it->second;
    h.touched = ++impl.clock;
    const auto v = std::find_if(h.versions.begin(), h.versions.end(),
                                [&](const Snapshot &s) { return s.tag == tag; });
    if (v == h.versions.end() || v->provenance == Provenance::Authored) return;
    if (v->provenance == Provenance::None) {
        // 首条展示行到来：变为 Restricted，并把暂存的承接行一并并入。
        v->provenance = Provenance::Restricted;
        v->seen.insert(v->carried.begin(), v->carried.end());
        v->carried.clear();
    }
    v->seen.insert(lines.begin(), lines.end());
}

std::optional<Snapshot> SnapshotStore::ByHash(const std::string &path,
                                              const std::string_view tag) const {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    const auto it = impl.paths.find(path);
    if (it == impl.paths.end()) return std::nullopt;
    for (const Snapshot &s : it->second.versions) {
        if (s.tag == tag) return s;
    }
    return std::nullopt;
}

std::optional<Snapshot> SnapshotStore::Head(const std::string &path) const {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    const auto it = impl.paths.find(path);
    if (it == impl.paths.end() || it->second.versions.empty()) return std::nullopt;
    return it->second.versions.front();
}

bool SnapshotStore::IssuedHash(const std::string &path, const std::string_view tag) const {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    const auto it = impl.paths.find(path);
    return it != impl.paths.end() && it->second.issued.contains(std::string(tag));
}

std::vector<std::string> SnapshotStore::PathsWithHash(const std::string_view tag) const {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    std::vector<std::string> out;
    for (const auto &[path, h] : impl.paths) {
        if (h.issued.contains(std::string(tag))) out.push_back(path);
    }
    return out;
}

void SnapshotStore::Invalidate(const std::string &path) {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    impl.paths.erase(path);
}

void SnapshotStore::Relocate(const std::string &from, const std::string &to) {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    const auto it = impl.paths.find(from);
    if (it == impl.paths.end()) return;
    PathHistory h = std::move(it->second);
    impl.paths.erase(it);
    impl.paths[to] = std::move(h);
    impl.Touch(to);
}

Registers SnapshotStore::Clipboard() const {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    return impl.regs;
}

void SnapshotStore::SetClipboard(Registers regs) {
    Impl &impl = ImplRef();
    const std::scoped_lock lock(impl.mu);
    impl.regs = std::move(regs);
}

}  // namespace thinking::edit
