#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/open.h"
#include "kernel/view/messages.h"
#include "kernel/view/view.h"
#include "support/timeout.h"
#include "thinking/session.h"

using thinking::kernel::canonical;
using thinking::kernel::DocOp;
using thinking::kernel::EntryOp;
using thinking::kernel::entryViewJson;
using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::kernel::Op;
using thinking::kernel::openViewToJson;
using thinking::kernel::SessionStore;
using thinking::kernel::ViewManager;
using thinking::kernel::ViewWindow;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static Json userBody(const std::string &text) {
    return objectOf({{"message", objectOf({{"role", Json("user")}, {"content", Json(text)}})}});
}

int main() {
    const auto base = std::filesystem::temp_directory_path() / "thinking-view-properties-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    const std::string root = base.string();
    const std::string sessionId = "0190f0e0-0000-7000-8000-0000000000aa";
    SessionStore store(root);
    auto created = store.createSession(sessionId, 1700000000000LL);
    check(created.has_value(), "viewprops.setup.create_session");
    {
        auto session = store.openWritable(sessionId);
        check(session.has_value(), "viewprops.setup.open");
        if (session) {
            auto committed =
                session->commit({Op{DocOp{"meta", 1,
                                          objectOf({{"sessionId", Json(sessionId)},
                                                    {"title", Json("Properties")},
                                                    {"cwd", Json("/tmp")},
                                                    {"writableRoots", Json::array()},
                                                    {"accessMode", Json("full")},
                                                    {"approvalMode", Json("auto")},
                                                    {"createdAt", Json(1700000000000LL)}})}}});
            check(committed.has_value(), "viewprops.setup.meta_commit");
        }
    }

    constexpr int kTotalEntries = 60;
    constexpr int kWindowMax = 10;
    constexpr int kWindowMin = 4;

    auto initial = store.openReadOnly(sessionId);
    check(initial.has_value(), "viewprops.initial_read");
    if (!initial) return 1;
    ViewManager manager(sessionId);
    auto opened =
        manager.openView(initial->state(), std::nullopt, ViewWindow{kWindowMax, kWindowMin});
    check(opened.has_value() && opened->entries.empty() && !opened->before.has_value(),
          "viewprops.initial_open_empty");
    if (!opened) return 1;
    const std::string viewId = opened->viewId;
    std::vector<std::string> currentWindow = {};
    std::map<std::string, std::string> immutableCanonical;
    std::set<std::string> everSeen;
    std::uint64_t lastSeq = initial->state().seq;

    std::atomic<bool> writerDone{false};
    std::atomic<int> writerError{0};
    std::atomic<bool> writerOpened{false};
    std::thread writer([&] {
        auto session = store.openWritable(sessionId);
        if (!session) {
            writerError.store(1);
            writerDone.store(true);
            return;
        }
        writerOpened.store(true);
        for (int i = 0; i < kTotalEntries; ++i) {
            EntryOp entry;
            entry.kind = "user";
            entry.body = userBody("prop-" + std::to_string(i));
            if (!session->commit({Op{entry}})) {
                writerError.store(2);
                break;
            }
            if ((i % 3) == 2) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        writerDone.store(true);
    });

    // 并发写者持有写锁时，第二个 openWritable 必须失败（单写者）。
    bool secondWriterChecked = false;
    bool sawConcurrentBusy = false;
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + thinking::test::scaledTimeout(20000);
    int snapshotsChecked = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!secondWriterChecked && writerOpened.load()) {
            auto second = store.openWritable(sessionId);
            sawConcurrentBusy = !second.has_value() && second.error().code == "session_busy";
            secondWriterChecked = true;
        }
        auto snapshot = store.openReadOnly(sessionId);
        if (snapshot) {
            const auto &state = snapshot->state();
            if (state.seq > lastSeq) {
                lastSeq = state.seq;
                ++snapshotsChecked;
                // 不可变 + 稳定 ID + 无重复。
                bool immutableOk = true;
                std::set<std::string> snapshotIds;
                for (const auto &id : state.entryOrder) {
                    const auto it = state.entries.find(id);
                    if (it == state.entries.end()) {
                        immutableOk = false;
                        continue;
                    }
                    if (!snapshotIds.insert(id).second) immutableOk = false;
                    const std::string text = canonical(entryViewJson(it->second));
                    const auto known = immutableCanonical.find(id);
                    if (known == immutableCanonical.end()) {
                        immutableCanonical.emplace(id, text);
                    } else if (known->second != text) {
                        immutableOk = false;
                    }
                }
                if (immutableOk)
                    check(true, "viewprops.entries_append_only_stable");
                else
                    check(false, "viewprops.entries_append_only_stable");

                // commitEvent 滑动窗口不丢旧、不重复、dropped 与新增互斥。
                auto event = manager.commitEvent(viewId, state);
                if (!event) {
                    check(false, "viewprops.commit_event_ok");
                } else {
                    std::set<std::string> windowSet(currentWindow.begin(), currentWindow.end());
                    for (const auto &dropped : event->dropped) {
                        if (!windowSet.erase(dropped)) {
                            check(false, "viewprops.dropped_was_in_window");
                        }
                    }
                    for (const auto &entry : event->entries) {
                        const auto existing = state.entries.find(entry.id);
                        if (existing == state.entries.end()) {
                            check(false, "viewprops.event_entry_exists");
                            continue;
                        }
                        if (!windowSet.insert(entry.id).second) {
                            check(false, "viewprops.event_no_duplicate");
                        }
                    }
                    currentWindow.assign(windowSet.begin(), windowSet.end());
                    // 与期望窗口（entryOrder 末尾 max 条）比对。
                    std::vector<std::string> expected;
                    const std::size_t count =
                        std::min(state.entryOrder.size(), static_cast<std::size_t>(kWindowMax));
                    expected.assign(state.entryOrder.end() - static_cast<std::ptrdiff_t>(count),
                                    state.entryOrder.end());
                    // currentWindow 是 set 排序，重新按 expected 顺序验证成员。
                    std::set<std::string> expectedSet(expected.begin(), expected.end());
                    bool windowOk =
                        windowSet == expectedSet &&
                        event->entries.size() + expectedSet.size() >=
                            std::min(state.entryOrder.size(), static_cast<std::size_t>(kWindowMax));
                    // 用一次新 openView 验证窗口内容/顺序/before。
                    auto fresh =
                        manager.openView(state, std::nullopt, ViewWindow{kWindowMax, kWindowMin});
                    if (!fresh) {
                        check(false, "viewprops.fresh_open");
                    } else {
                        bool freshIds = fresh->entries.size() == expected.size();
                        for (std::size_t i = 0; i < fresh->entries.size() && freshIds; ++i) {
                            if (fresh->entries[i].id != expected[i]) freshIds = false;
                        }
                        if (count < state.entryOrder.size()) {
                            if (!fresh->before.has_value() ||
                                *fresh->before !=
                                    state.entryOrder[state.entryOrder.size() - count - 1]) {
                                freshIds = false;
                            }
                        } else if (fresh->before.has_value()) {
                            freshIds = false;
                        }
                        windowOk = windowOk && freshIds;
                        // before 指向窗口前一条；loadEarlier 从 before 向前连续补齐且不重。
                        if (freshIds && fresh->before.has_value()) {
                            auto earlier = manager.loadEarlier(viewId, state, *fresh->before, 7);
                            if (!earlier) {
                                check(false, "viewprops.load_earlier_ok");
                            } else {
                                std::set<std::string> seenInPage;
                                for (const auto &item : earlier->items) {
                                    if (!seenInPage.insert(item.id).second) {
                                        windowOk = false;
                                    }
                                    if (windowSet.contains(item.id)) windowOk = false;
                                }
                                if (!earlier->items.empty() &&
                                    earlier->items.back().id != *fresh->before) {
                                    windowOk = false;
                                }
                                if (earlier->before.has_value() &&
                                    !state.entries.contains(*earlier->before)) {
                                    windowOk = false;
                                }
                            }
                        }
                        // fillGap 与 seq 区间过滤一致。
                        const std::uint64_t fromSeq = state.seq > 4 ? state.seq - 4 : 1;
                        const std::uint64_t toSeq = state.seq;
                        auto gap = manager.fillGap(viewId, state, fromSeq, toSeq);
                        if (!gap) {
                            check(false, "viewprops.fill_gap_ok");
                        } else {
                            std::vector<std::string> expectedGap;
                            for (const auto &id : state.entryOrder) {
                                const auto &entry = state.entries.at(id);
                                if (entry.seq >= fromSeq && entry.seq <= toSeq) {
                                    expectedGap.push_back(id);
                                }
                            }
                            bool gapOk = gap->items.size() == expectedGap.size();
                            for (std::size_t i = 0; i < gap->items.size() && gapOk; ++i) {
                                if (gap->items[i].id != expectedGap[i]) gapOk = false;
                            }
                            windowOk = windowOk && gapOk;
                        }
                        // resume：cursor 之前的已见集合 → 只补未见新条目。
                        if (state.seq >= 3) {
                            const std::uint64_t cursor = state.seq - 2;
                            std::set<std::string> seen;
                            for (const auto &id : state.entryOrder) {
                                if (state.entries.at(id).seq <= cursor) seen.insert(id);
                            }
                            auto resumed = manager.resume(viewId, state, cursor, seen);
                            if (!resumed) {
                                check(false, "viewprops.resume_ok");
                            } else {
                                std::vector<std::string> expectedNew;
                                for (const auto &id : state.entryOrder) {
                                    const auto &entry = state.entries.at(id);
                                    if (entry.seq > cursor && !seen.contains(id)) {
                                        expectedNew.push_back(id);
                                    }
                                }
                                bool resumeOk = resumed->cursor == state.seq;
                                if (resumeOk && expectedNew.size() <= kWindowMax) {
                                    // 窗口内新条目均出现且无重复。
                                    std::set<std::string> resumedIds;
                                    for (const auto &entry : resumed->entries) {
                                        if (!resumedIds.insert(entry.id).second) resumeOk = false;
                                        if (seen.contains(entry.id)) resumeOk = false;
                                    }
                                    for (const auto &id : expectedNew) {
                                        if (!resumedIds.contains(id)) resumeOk = false;
                                    }
                                }
                                windowOk = windowOk && resumeOk;
                            }
                        }
                    }
                    if (windowOk)
                        check(true, "viewprops.window_page_resume_properties");
                    else
                        check(false, "viewprops.window_page_resume_properties");
                }
                for (const auto &id : state.entryOrder) everSeen.insert(id);
            }
        }
        if (writerDone.load()) {
            // 读到一个包含全部写入的最终快照后结束。
            auto finalCheck = store.openReadOnly(sessionId);
            if (finalCheck &&
                finalCheck->state().entries.size() == static_cast<std::size_t>(kTotalEntries)) {
                if (finalCheck->state().seq > lastSeq) continue;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    writer.join();
    check(writerError.load() == 0, "viewprops.writer_ok");
    check(secondWriterChecked && sawConcurrentBusy, "viewprops.single_writer_busy");
    check(snapshotsChecked >= 5, "viewprops.concurrent_snapshots_observed");

    // 最终完整窗口/loadEarlier 分页遍历：不丢旧、不重复、id 稳定。
    auto finalRo = store.openReadOnly(sessionId);
    check(finalRo.has_value(), "viewprops.final_read");
    if (finalRo) {
        const auto &state = finalRo->state();
        check(state.entryOrder.size() == static_cast<std::size_t>(kTotalEntries),
              "viewprops.final_entry_count");
        auto finalOpen = manager.openView(state, std::nullopt, ViewWindow{kWindowMax, kWindowMin});
        check(finalOpen.has_value(), "viewprops.final_open");
        if (finalOpen) {
            std::set<std::string> windowIds;
            for (const auto &entry : finalOpen->entries) windowIds.insert(entry.id);
            std::set<std::string> pagedIds = windowIds;
            std::optional<std::string> before = finalOpen->before;
            bool pagingOk = true;
            int pages = 0;
            while (before.has_value()) {
                auto page = manager.loadEarlier(finalOpen->viewId, state, *before, 7);
                if (!page || page->items.empty()) {
                    pagingOk = false;
                    break;
                }
                for (const auto &item : page->items) {
                    if (!pagedIds.insert(item.id).second) pagingOk = false;
                }
                if (page->before.has_value() && *page->before == *before) pagingOk = false;
                before = page->before;
                ++pages;
                if (pages > 64) {
                    pagingOk = false;
                    break;
                }
            }
            check(pagingOk && pagedIds.size() == state.entryOrder.size(),
                  "viewprops.paginate_all_no_loss_no_dup");
            check(pagedIds == everSeen, "viewprops.seen_ids_stable");
            check(!finalOpen->entries.empty() &&
                      finalOpen->entries.back().id == state.entryOrder.back(),
                  "viewprops.window_suffix_latest");
            // 全部条目 canonical 与首次记录一致。
            bool stable = true;
            for (const auto &id : state.entryOrder) {
                const auto known = immutableCanonical.find(id);
                if (known == immutableCanonical.end() ||
                    known->second != canonical(entryViewJson(state.entries.at(id)))) {
                    stable = false;
                }
            }
            check(stable, "viewprops.final_ids_immutable");
        }
    }
    std::filesystem::remove_all(base);
    return g_fail == 0 ? 0 : 1;
}
