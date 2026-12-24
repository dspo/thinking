#include "kernel/log/split.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "kernel/commit/ops.h"
#include "kernel/common/io.h"
#include "kernel/log/blob.h"
#include "kernel/state/apply.h"

namespace thinking::kernel::split {

namespace {

constexpr char kEntriesFile[] = "entries.log";
constexpr char kTasksFile[] = "tasks.log";
constexpr char kMiscFile[] = "misc.log";

std::string recordLine(std::uint64_t seq, std::uint64_t index, const Json &op) {
    return canonical(objectOf({{"seq", Json(static_cast<std::int64_t>(seq))},
                               {"i", Json(static_cast<std::int64_t>(index))},
                               {"op", op}})) +
           "\n";
}

std::expected<void, Error> appendFile(const std::filesystem::path &target, std::string_view content,
                                      bool fsync) {
    std::error_code ec;
    if (!target.parent_path().empty()) {
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) return std::unexpected(Error{"io_error", "create dir: " + ec.message()});
    }
#if defined(_WIN32)
    const int fd = ::_open(target.string().c_str(), _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY,
                           _S_IREAD | _S_IWRITE);
    if (fd < 0) return std::unexpected(Error{"io_error", "open append file"});
    const auto written = writeAll(fd, content);
    const auto synced = written && fsync ? fsyncFd(fd) : written;
    ::_close(fd);
#else
    const int fd = ::open(target.string().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return std::unexpected(Error{"io_error", "open append file"});
    const auto written = writeAll(fd, content);
    const auto synced = written && fsync ? fsyncFd(fd) : written;
    ::close(fd);
#endif
    if (!written) return std::unexpected(written.error());
    return synced;
}

std::string charKind(std::string_view opKind) {
    if (opKind == "entry") return "e";
    if (opKind == "task") return "t";
    if (opKind == "doc" || opKind == "doc_patch") return "d";
    if (opKind == "effect") return "f";
    return "m";
}

std::string docFilePath(std::string_view sessionDir, std::string_view name) {
    return (std::filesystem::path(sessionDir) / "docs" / (std::string(name) + ".log")).string();
}

std::string journalFilePath(std::string_view sessionDir, std::string_view taskId) {
    return (std::filesystem::path(sessionDir) / "journals" / (std::string(taskId) + ".jsonl"))
        .string();
}

template <typename Fn>
void forEachRecordFile(std::string_view sessionDir, Fn fn) {
    const std::filesystem::path base(sessionDir);
    fn((base / kEntriesFile).string(), 'e');
    fn((base / kTasksFile).string(), 't');
    fn((base / kMiscFile).string(), 'm');
    for (const char *sub : {"docs", "journals"}) {
        std::error_code ec;
        const std::filesystem::path dir = base / sub;
        if (!std::filesystem::is_directory(dir, ec)) continue;
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) break;
            const std::string name = entry.path().filename().string();
            const bool isLog = name.ends_with(".log") || name.ends_with(".jsonl");
            if (isLog && entry.is_regular_file(ec)) {
                fn(entry.path().string(), std::string_view(sub) == "journals" ? 'f' : 'd');
            }
        }
    }
}

void loadRecordsFromFile(const std::string &path, char kind, std::uint64_t baseSeq,
                         LoadedRecords *loaded) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty()) continue;
        auto parsed = parseJson(line);
        if (!parsed || !parsed->isObject()) continue;
        const Json *seq = parsed->find("seq");
        const Json *index = parsed->find("i");
        const Json *op = parsed->find("op");
        if (seq == nullptr || !seq->isInt() || seq->asInt() <= 0 || index == nullptr ||
            !index->isInt() || index->asInt() < 0 || op == nullptr) {
            continue;
        }
        const auto seqValue = static_cast<std::uint64_t>(seq->asInt());
        if (seqValue <= baseSeq) continue;
        loaded->ops.insert_or_assign(
            RecordKey{kind, seqValue, static_cast<std::uint64_t>(index->asInt())}, *op);
    }
}

}  // namespace

std::string commitsPattern() { return "commits-"; }

bool isMarkerFileName(std::string_view name) {
    return name.starts_with("commits-") && name.ends_with(".log");
}

std::expected<std::uint64_t, Error> maxSegmentIndex(std::string_view sessionDir) {
    std::uint64_t maxIndex = 0;
    std::error_code ec;
    for (const auto &entry :
         std::filesystem::directory_iterator(std::filesystem::path(sessionDir), ec)) {
        const std::string name = entry.path().filename().string();
        if (!isMarkerFileName(name) || name.size() <= 12) continue;
        const std::string digits = name.substr(8, name.size() - 12);
        if (digits.empty()) continue;
        std::uint64_t index = 0;
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), index);
        if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size()) continue;
        maxIndex = std::max(maxIndex, index);
    }
    if (ec) return std::unexpected(Error{"io_error", "list segments: " + ec.message()});
    return maxIndex;
}

std::expected<std::map<std::string, std::string>, Error> prepareOps(std::string_view sessionDir,
                                                                    std::uint64_t seq,
                                                                    const Json &wireOps,
                                                                    Json *descriptorsOut) {
    if (!wireOps.isArray()) return std::unexpected(Error{"invalid_op", "ops must be an array"});
    std::map<std::string, std::string> byFile;
    Json descriptors = Json::array();
    BlobStore blobs(std::string(sessionDir), false);
    for (std::size_t i = 0; i < wireOps.asArray().size(); ++i) {
        const Json &op = wireOps.asArray()[i];
        Json resolved;
        const Json *view = &op;
        if (BlobStore::isRef(op)) {
            auto decoded = blobs.decode(op);
            if (!decoded) return std::unexpected(decoded.error());
            resolved = std::move(*decoded);
            view = &resolved;
        }
        if (!view->isObject() || view->find("op") == nullptr || !view->find("op")->isString()) {
            return std::unexpected(Error{"invalid_op", "op missing kind"});
        }
        const std::string &opKind = view->find("op")->asString();
        const std::string kind = charKind(opKind);
        std::string path;
        if (opKind == "entry") {
            path = (std::filesystem::path(sessionDir) / kEntriesFile).string();
        } else if (opKind == "task") {
            path = (std::filesystem::path(sessionDir) / kTasksFile).string();
        } else if (opKind == "doc" || opKind == "doc_patch") {
            const Json *name = view->find("name");
            if (name == nullptr || !name->isString()) {
                return std::unexpected(Error{"invalid_op", "doc op missing name"});
            }
            path = docFilePath(sessionDir, name->asString());
        } else if (opKind == "effect") {
            const Json *key = view->find("key");
            if (key == nullptr || !key->isString()) {
                return std::unexpected(Error{"invalid_op", "effect op missing key"});
            }
            const std::string &keyText = key->asString();
            const std::size_t colon = keyText.find(':');
            const std::string taskId =
                colon == std::string::npos ? std::string("_") : keyText.substr(0, colon);
            path = journalFilePath(sessionDir, taskId);
        } else {
            path = (std::filesystem::path(sessionDir) / kMiscFile).string();
        }
        byFile[path] += recordLine(seq, i, op);
        descriptors.asArray().emplace_back(
            objectOf({{"k", Json(kind)}, {"i", Json(static_cast<std::int64_t>(i))}}));
    }
    if (descriptorsOut != nullptr) *descriptorsOut = std::move(descriptors);
    return byFile;
}

std::expected<void, Error> writeRecords(const std::map<std::string, std::string> &byFile,
                                        bool fsync) {
    std::set<std::filesystem::path> dirsToSync;
    for (const auto &[path, content] : byFile) {
        const std::filesystem::path target(path);
        if (fsync) {
            std::error_code existsEc;
            const bool fileExisted = std::filesystem::exists(target, existsEc);
            if (existsEc || !fileExisted) {
                // 新建文件或新建子目录时，对缺失目录链与首个已存在祖先目录 fsync，
                // 保证 marker 落盘前记录文件的目录项已持久化。
                std::filesystem::path cur = target.parent_path();
                while (!cur.empty()) {
                    std::error_code ec;
                    const bool exists = std::filesystem::exists(cur, ec);
                    if (!ec && exists) break;
                    dirsToSync.insert(cur);
                    cur = cur.parent_path();
                }
                if (!cur.empty()) dirsToSync.insert(cur);
            }
        }
        auto appended = appendFile(target, content, fsync);
        if (!appended) return std::unexpected(appended.error());
    }
    if (fsync) {
        for (const auto &dir : dirsToSync) {
            auto synced = fsyncDir(dir.string());
            if (!synced) return std::unexpected(synced.error());
        }
    }
    return {};
}

std::expected<std::string, Error> encodeMarker(std::uint64_t seq, std::int64_t ts,
                                               std::string_view crc, const Json &descriptors) {
    const Json marker = objectOf({{"kind", Json("marker")},
                                  {"seq", Json(static_cast<std::int64_t>(seq))},
                                  {"ts", Json(ts)},
                                  {"crc", Json(std::string(crc))},
                                  {"ops", descriptors}});
    return canonical(marker);
}

std::expected<Marker, Error> parseMarker(std::string_view line) {
    auto parsed = parseJson(line);
    if (!parsed || !parsed->isObject()) {
        return std::unexpected(Error{"log_corrupt", "marker invalid JSON"});
    }
    const Json &obj = *parsed;
    const Json *kind = obj.find("kind");
    const Json *seq = obj.find("seq");
    const Json *ts = obj.find("ts");
    const Json *crc = obj.find("crc");
    const Json *ops = obj.find("ops");
    if (kind == nullptr || !kind->isString() || kind->asString() != "marker" || seq == nullptr ||
        !seq->isInt() || seq->asInt() <= 0 || ts == nullptr || !ts->isInt() || crc == nullptr ||
        !crc->isString() || ops == nullptr || !ops->isArray()) {
        return std::unexpected(Error{"log_corrupt", "marker fields invalid"});
    }
    for (const auto &desc : ops->asArray()) {
        if (!desc.isObject() || desc.find("k") == nullptr || !desc.find("k")->isString() ||
            desc.find("i") == nullptr || !desc.find("i")->isInt() || desc.find("i")->asInt() < 0) {
            return std::unexpected(Error{"log_corrupt", "marker descriptor invalid"});
        }
    }
    Marker marker;
    marker.seq = static_cast<std::uint64_t>(seq->asInt());
    marker.ts = ts->asInt();
    marker.crc = crc->asString();
    marker.descriptors = *ops;
    return marker;
}

std::expected<LoadedRecords, Error> loadRecords(std::string_view sessionDir,
                                                std::uint64_t baseSeq) {
    LoadedRecords loaded;
    forEachRecordFile(sessionDir, [&loaded, baseSeq](const std::string &path, char kind) {
        loadRecordsFromFile(path, kind, baseSeq, &loaded);
    });
    return loaded;
}

std::expected<SessionState, Error> loadEntries(std::string_view sessionDir, std::uint64_t maxSeq) {
    const std::string path = (std::filesystem::path(sessionDir) / kEntriesFile).string();
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        if (!std::filesystem::exists(path)) {
            SessionState empty;
            empty.seq = maxSeq;
            return empty;
        }
        return std::unexpected(Error{"io_error", "cannot open entries.log"});
    }
    BlobStore blobs(std::string(sessionDir), false);
    std::map<std::uint64_t, std::vector<std::pair<std::uint64_t, Op>>> grouped;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty()) continue;
        auto parsed = parseJson(line);
        if (!parsed || !parsed->isObject()) continue;
        const Json *seqField = parsed->find("seq");
        const Json *indexField = parsed->find("i");
        const Json *opField = parsed->find("op");
        if (seqField == nullptr || !seqField->isInt() || seqField->asInt() <= 0 ||
            indexField == nullptr || !indexField->isInt() || indexField->asInt() < 0 ||
            opField == nullptr) {
            continue;
        }
        const auto seq = static_cast<std::uint64_t>(seqField->asInt());
        if (seq > maxSeq) continue;
        auto decoded = blobs.decode(*opField);
        if (!decoded) return std::unexpected(decoded.error());
        auto op = parseOp(*decoded);
        if (!op) return std::unexpected(op.error());
        if (!std::holds_alternative<EntryOp>(*op)) {
            return std::unexpected(Error{"log_corrupt", "non-entry record in entries.log"});
        }
        grouped[seq].emplace_back(static_cast<std::uint64_t>(indexField->asInt()), std::move(*op));
    }
    SessionState state;
    for (auto &[seq, items] : grouped) {
        std::ranges::stable_sort(items,
                                 [](const auto &a, const auto &b) { return a.first < b.first; });
        std::vector<Op> ops;
        ops.reserve(items.size());
        for (auto &item : items) ops.push_back(std::move(item.second));
        auto applied = applyCommit(&state, seq, ops);
        if (!applied) return std::unexpected(applied.error());
    }
    state.seq = maxSeq;
    return state;
}

std::set<std::string> collectRecordRefs(std::string_view sessionDir, const BlobStore &blobs) {
    std::set<std::string> refs;
    forEachRecordFile(sessionDir, [&refs, &blobs](const std::string &path, char) {
        std::ifstream file(path, std::ios::binary);
        if (!file) return;
        std::string line;
        while (std::getline(file, line)) {
            if (line.empty()) continue;
            auto parsed = parseJson(line);
            if (!parsed || !parsed->isObject()) continue;
            const Json *op = parsed->find("op");
            if (op == nullptr) continue;
            const auto found = blobs.collectRefs(*op);
            refs.insert(found.begin(), found.end());
        }
    });
    return refs;
}

std::expected<void, Error> repairRecordFiles(std::string_view sessionDir) {
    std::expected<void, Error> result;
    forEachRecordFile(sessionDir, [&result](const std::string &path, char) {
        if (!result) return;
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec) return;
        if (size == 0) return;
        auto content = readWholeFile(path);
        if (!content) return;
        std::size_t keep = content->size();
        const bool endsNewline = !content->empty() && content->back() == '\n';
        if (!endsNewline) {
            const std::size_t lastNl = content->rfind('\n');
            keep = lastNl == std::string::npos ? 0 : lastNl + 1;
        }
        // 结尾完整行之外若还有无法解析的非残行（极少见），一并按末尾完整行处理。
        if (keep > 0) {
            const std::size_t prevNl =
                keep >= 2 ? content->rfind('\n', keep - 2) : std::string::npos;
            const std::size_t start = prevNl == std::string::npos ? 0 : prevNl + 1;
            const std::string_view lastLine(*content);
            const std::string_view line = lastLine.substr(start, keep - 1 - start);
            auto parsed = parseJson(line);
            if (!parsed || !parsed->isObject()) {
                keep = start;
            }
        }
        if (keep == content->size()) return;
        auto truncated = truncateFile(path, keep);
        if (!truncated) result = std::unexpected(truncated.error());
    });
    return result;
}

std::expected<void, Error> pruneRecordsAfter(std::string_view sessionDir, std::uint64_t cutoffSeq) {
    std::expected<void, Error> result;
    forEachRecordFile(sessionDir, [&result, cutoffSeq](const std::string &path, char) {
        if (!result) return;
        auto content = readWholeFile(path);
        if (!content) return;
        std::string kept;
        std::size_t pos = 0;
        bool changed = false;
        while (pos < content->size()) {
            const std::size_t nl = content->find('\n', pos);
            if (nl == std::string::npos) break;
            const std::string_view line(*content);
            const std::string_view text = line.substr(pos, nl - pos);
            pos = nl + 1;
            auto parsed = parseJson(text);
            const Json *seqField = parsed && parsed->isObject() ? parsed->find("seq") : nullptr;
            if (seqField == nullptr || !seqField->isInt() || seqField->asInt() <= 0 ||
                std::cmp_greater(seqField->asInt(), cutoffSeq)) {
                changed = true;
                continue;
            }
            kept.append(text);
            kept.push_back('\n');
        }
        if (pos < content->size()) changed = true;
        if (!changed) return;
        if (kept.empty()) {
            std::error_code rmEc;
            std::filesystem::remove(path, rmEc);
            return;
        }
        auto written = writeAtomicFile(path, kept);
        if (!written) result = std::unexpected(written.error());
    });
    return result;
}

std::expected<void, Error> resetCheckpoint(std::string_view sessionDir, std::uint64_t baseSeq) {
    (void)baseSeq;
    const std::filesystem::path base(sessionDir);
    std::error_code ec;
    auto removeFile = [](const std::filesystem::path &path) {
        std::error_code rmEc;
        std::filesystem::remove(path, rmEc);
    };
    removeFile(base / kTasksFile);
    removeFile(base / kMiscFile);
    // journals：checkpoint 快照保存活跃 effects；旧 tail journal 记录可回收。
    {
        std::error_code dirEc;
        const auto dir = base / "journals";
        if (std::filesystem::is_directory(dir, dirEc)) {
            for (const auto &entry : std::filesystem::directory_iterator(dir, dirEc)) {
                if (entry.is_regular_file(dirEc)) removeFile(entry.path());
            }
        }
    }
    // docs：快照保存当前文档值；旧 tail 记录可回收（entries.log 不回收，是唯一转录存储）。
    std::filesystem::remove_all(base / "docs", ec);
    if (ec) return std::unexpected(Error{"io_error", "cleanup docs: " + ec.message()});
    return {};
}

}  // namespace thinking::kernel::split
