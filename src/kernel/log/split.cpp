#include "kernel/log/split.h"

#include <algorithm>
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

#include "kernel/common/io.h"
#include "kernel/log/blob.h"
#include "kernel/state/fold.h"

namespace thinking::kernel::split {

namespace {

constexpr char kEntriesFile[] = "entries.log";
constexpr char kTasksFile[] = "tasks.log";
constexpr char kMiscFile[] = "misc.log";
constexpr char kTasksCurrentFile[] = "tasks.json";

bool isDocHistoryName(std::string_view name) {
    return docHistoryOf(name) == DocHistory::Rewindable;
}

std::string recordLine(std::uint64_t seq, std::uint64_t index, const Json &op) {
    return canonical(objectOf({{"seq", Json(static_cast<std::int64_t>(seq))},
                               {"i", Json(static_cast<std::int64_t>(index))},
                               {"op", op}})) +
           "\n";
}

std::expected<void, Error> appendDurable(std::string_view path, std::string_view content) {
    const std::filesystem::path target(path);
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
    const auto synced = written ? fsyncFd(fd) : written;
    ::_close(fd);
    if (!written) return std::unexpected(written.error());
    return synced;
#else
    const int fd = ::open(target.string().c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return std::unexpected(Error{"io_error", "open append file"});
    const auto written = writeAll(fd, content);
    const auto synced = written ? fsyncFd(fd) : written;
    ::close(fd);
    if (!written) return std::unexpected(written.error());
    return synced;
#endif
}

std::string charKind(std::string_view opKind) {
    if (opKind == "entry") return "e";
    if (opKind == "task") return "t";
    if (opKind == "doc" || opKind == "doc_patch") return "d";
    if (opKind == "effect") return "f";
    return "m";
}

std::string docFilePath(std::string_view sessionDir, std::string_view name, bool history) {
    const std::filesystem::path base(sessionDir);
    return (base / "docs" / (history ? "history" : "latest") / (std::string(name) + ".log"))
        .string();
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
    for (const char *sub : {"docs/latest", "docs/history", "journals"}) {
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

std::expected<std::string, Error> appendOps(std::string_view sessionDir, std::uint64_t seq,
                                            const Json &wireOps, Json *descriptorsOut) {
    if (!wireOps.isArray()) return std::unexpected(Error{"invalid_op", "ops must be an array"});
    std::map<std::string, std::string> byFile;
    Json::Array descriptors;
    descriptors.reserve(wireOps.asArray().size());
    BlobStore blobs(std::string(sessionDir), true);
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
            path = docFilePath(sessionDir, name->asString(), isDocHistoryName(name->asString()));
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
        Json encodedOp = op;
        // 记录本身只保留 wire 值（CommitBuilder 已对 ops 做过 blob 编码）。
        byFile[path] += recordLine(seq, i, encodedOp);
        descriptors.emplace_back(
            objectOf({{"k", Json(kind)}, {"i", Json(static_cast<std::int64_t>(i))}}));
        (void)blobs;
    }
    for (const auto &[path, content] : byFile) {
        auto appended = appendDurable(path, content);
        if (!appended) return std::unexpected(appended.error());
    }
    if (descriptorsOut != nullptr) *descriptorsOut = Json(std::move(descriptors));
    return std::string();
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

std::set<std::string> collectRecordRefs(std::string_view sessionDir, const BlobStore &blobs) {
    std::set<std::string> refs;
    forEachRecordFile(sessionDir, [&refs, &blobs](const std::string &path, char) {
        auto content = readWholeFile(path);
        if (!content) return;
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

std::expected<void, Error> resetCheckpoint(std::string_view sessionDir, std::uint64_t baseSeq,
                                           const SessionState &state) {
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
    // entries.log：重写为当前全部 entries（保持独立持久化的不可变历史）。
    {
        BlobStore blobs(std::string(sessionDir), true);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> order;
        order.reserve(state.entries.size());
        for (const auto &[id, entry] : state.entries) {
            const std::size_t lastDash = id.rfind('-');
            std::uint64_t index = 0;
            if (lastDash != std::string::npos) {
                const std::string digits = id.substr(lastDash + 1);
                bool ok = !digits.empty();
                for (const char c : digits) {
                    if (c < '0' || c > '9') {
                        ok = false;
                        break;
                    }
                    index = index * 10U + static_cast<std::uint64_t>(c - '0');
                }
                if (!ok) index = 0;
            }
            order.emplace_back(entry.seq, index);
        }
        std::ranges::sort(order);
        std::string content;
        for (const auto &[seq, index] : order) {
            const std::string id = "e-" + std::to_string(seq) + "-" + std::to_string(index);
            const auto it = state.entries.find(id);
            if (it == state.entries.end()) continue;
            Json op = objectOf({{"op", Json("entry")},
                                {"kind", Json(it->second.kind)},
                                {"body", it->second.body}});
            if (it->second.parentId) op.asObject().emplace("parent", Json(*it->second.parentId));
            auto encoded = blobs.encode(op);
            if (!encoded) return std::unexpected(encoded.error());
            content += recordLine(seq, index, *encoded);
        }
        auto written = writeAtomicFile((base / kEntriesFile).string(), content);
        if (!written) return std::unexpected(written.error());
    }
    // tasks.json：当前 TaskRecord 值；tasks.log 只保留 checkpoint 之后增量。
    {
        const Json stateJson = stateToJson(state);
        const Json *tasks = stateJson.find("tasks");
        if (tasks == nullptr) return std::unexpected(Error{"io_error", "state tasks missing"});
        const Json current =
            objectOf({{"seq", Json(static_cast<std::int64_t>(baseSeq))}, {"tasks", *tasks}});
        auto written =
            writeAtomicFile((base / kTasksCurrentFile).string(), canonical(current) + "\n");
        if (!written) return std::unexpected(written.error());
    }
    // docs/latest：写当前 JSON 值并清掉 tail delta log；rewindable 保留 history base+delta。
    {
        std::error_code dirEc;
        const auto latestDir = base / "docs" / "latest";
        if (std::filesystem::is_directory(latestDir, dirEc)) {
            for (const auto &entry : std::filesystem::directory_iterator(latestDir, dirEc)) {
                if (entry.is_regular_file(dirEc)) removeFile(entry.path());
            }
        }
        for (const auto &[name, doc] : state.docs) {
            if (docHistoryOf(name) != DocHistory::Latest) continue;
            const std::filesystem::path path = latestDir / (name + ".json");
            const Json current = objectOf({{"seq", Json(static_cast<std::int64_t>(baseSeq))},
                                           {"v", Json(doc.v)},
                                           {"value", doc.value}});
            auto written = writeAtomicFile(path.string(), canonical(current) + "\n");
            if (!written) return std::unexpected(written.error());
        }
    }
    return {};
}

}  // namespace thinking::kernel::split
