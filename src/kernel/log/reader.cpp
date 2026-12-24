#include "kernel/log/reader.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/split.h"

namespace thinking::kernel {

namespace {

struct SegmentFile {
    std::uint64_t index = 0;
    std::filesystem::path path;
};

struct MarkerLine {
    split::Marker marker;
    std::filesystem::path path;
    std::uint64_t lineStart = 0;
};

std::expected<std::vector<SegmentFile>, Error> listSegments(const std::filesystem::path &dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return std::unexpected(Error{"not_found", "session directory not found"});
    }
    std::vector<SegmentFile> segments;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) return std::unexpected(Error{"io_error", "list session dir: " + ec.message()});
        const std::string name = entry.path().filename().string();
        if (!split::isMarkerFileName(name)) continue;
        const std::string digits = name.substr(8, name.size() - 12);
        if (digits.empty()) continue;
        bool allDigits = true;
        for (const char c : digits) {
            if (c < '0' || c > '9') {
                allDigits = false;
                break;
            }
        }
        if (!allDigits) continue;
        std::uint64_t index = 0;
        for (const char c : digits) {
            index = index * 10U + static_cast<std::uint64_t>(c - '0');
        }
        segments.push_back(SegmentFile{index, entry.path()});
    }
    if (ec) return std::unexpected(Error{"io_error", "list session dir: " + ec.message()});
    std::ranges::sort(segments,
                      [](const SegmentFile &a, const SegmentFile &b) { return a.index < b.index; });
    return segments;
}

std::expected<std::string, Error> readSegment(const std::filesystem::path &path) {
    return readWholeFile(path.string());
}

bool hasLaterMarkerData(const std::vector<SegmentFile> &segments, std::size_t segmentIndex,
                        const std::string &content, std::size_t nextPos) {
    if (nextPos < content.size()) return true;
    for (std::size_t later = segmentIndex + 1; later < segments.size(); ++later) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(segments[later].path, ec);
        if (!ec && size > 0) return true;
    }
    return false;
}

std::expected<std::vector<LogCommit>, Error> reconstructCommits(
    std::string_view sessionDir, std::uint64_t baseSeq, const std::vector<MarkerLine> &markers,
    const BlobStore &blobs, std::size_t *validCount) {
    auto loaded = split::loadRecords(sessionDir, baseSeq);
    if (!loaded) return std::unexpected(loaded.error());
    std::vector<LogCommit> commits;
    commits.reserve(markers.size());
    for (const auto &line : markers) {
        const auto &marker = line.marker;
        Json::Array wireOps;
        bool ok = true;
        for (const auto &desc : marker.descriptors.asArray()) {
            const std::uint64_t index = static_cast<std::uint64_t>(desc.find("i")->asInt());
            const std::string &kindText = desc.find("k")->asString();
            const char kind = kindText.empty() ? 'm' : kindText.front();
            const auto found = loaded->ops.find({kind, marker.seq, index});
            if (found == loaded->ops.end()) {
                ok = false;
                break;
            }
            wireOps.push_back(found->second);
        }
        if (!ok) {
            return std::unexpected(Error{"log_corrupt", "missing category record"});
        }
        const Json wireArray = Json(std::move(wireOps));
        const Json crcInput = objectOf({{"ops", wireArray},
                                        {"seq", Json(static_cast<std::int64_t>(marker.seq))},
                                        {"ts", Json(marker.ts)}});
        if (xxh3_hex(canonical(crcInput)) != marker.crc) {
            return std::unexpected(Error{"log_corrupt", "category payload crc mismatch"});
        }
        auto resolved = blobs.decode(wireArray);
        if (!resolved) return std::unexpected(resolved.error());
        commits.push_back(LogCommit{marker.seq, marker.ts, std::move(*resolved), {}});
        if (validCount != nullptr) *validCount = commits.size();
    }
    return commits;
}

}  // namespace

std::expected<LogReader, Error> LogReader::openImpl(std::string_view sessionDir, bool writable) {
    auto header = readHeader(sessionDir);
    if (!header) return std::unexpected(header.error());
    if (header->format != kLogFormat) {
        return std::unexpected(Error{"unsupported_format", "unsupported log format"});
    }
    std::unique_ptr<WriteLock> lock;
    if (writable) {
        auto acquired = WriteLock::acquire(sessionDir);
        if (!acquired) return std::unexpected(acquired.error());
        lock = std::move(*acquired);
    }
    if (writable) {
        auto repaired = split::repairRecordFiles(sessionDir);
        if (!repaired) return std::unexpected(repaired.error());
    }
    auto segments = listSegments(std::filesystem::path(sessionDir));
    if (!segments) return std::unexpected(segments.error());
    auto base = readBaseSeq(sessionDir);
    if (!base) return std::unexpected(base.error());

    LogReader reader;
    reader.m_header = *header;
    reader.m_readOnly = !writable;
    reader.m_baseSeq = base->value_or(0);
    reader.m_blobs = BlobStore(std::string(sessionDir), false);
    if (writable) reader.m_lock = std::move(lock);
    const std::uint64_t baseSeq = reader.m_baseSeq;
    std::uint64_t expectedSeq = baseSeq + 1;
    std::vector<MarkerLine> markers;
    std::vector<bool> segmentKept(segments->size(), false);

    for (std::size_t s = 0; s < segments->size(); ++s) {
        auto content = readSegment((*segments)[s].path);
        if (!content) return std::unexpected(content.error());
        std::size_t pos = 0;
        while (pos < content->size()) {
            const std::size_t lineStart = pos;
            const std::size_t nl = content->find('\n', pos);
            const bool hasNewline = nl != std::string::npos;
            const std::string_view line =
                std::string_view(*content).substr(pos, hasNewline ? nl - pos : std::string::npos);
            const std::size_t nextPos = hasNewline ? nl + 1 : content->size();
            auto parsed = hasNewline ? split::parseMarker(line)
                                     : std::unexpected(Error{"log_corrupt", "missing newline"});
            if (parsed && parsed->seq <= baseSeq) {
                pos = nextPos;
                continue;
            }
            if (!parsed || parsed->seq != expectedSeq) {
                const bool laterData = hasLaterMarkerData(*segments, s, *content, nextPos);
                if (writable && laterData) {
                    return std::unexpected(
                        Error{"log_corrupt", "invalid marker followed by non-empty data"});
                }
                if (writable) {
                    auto trunc = truncateFile((*segments)[s].path.string(), lineStart);
                    if (!trunc) return std::unexpected(trunc.error());
                }
                reader.m_truncated = true;
                reader.m_corruptTail = laterData;
                break;
            }
            markers.push_back(MarkerLine{std::move(*parsed), (*segments)[s].path, lineStart});
            segmentKept[s] = true;
            ++expectedSeq;
            pos = nextPos;
        }
        if (reader.m_truncated) break;
    }

    std::size_t validCount = 0;
    auto reconstructed =
        reconstructCommits(sessionDir, baseSeq, markers, reader.m_blobs, &validCount);
    if (!reconstructed) {
        auto loadPrefix = [&]() -> std::expected<void, Error> {
            if (validCount == 0) return {};
            auto prefix = reconstructCommits(
                sessionDir, baseSeq,
                std::vector<MarkerLine>(markers.begin(),
                                        markers.begin() + static_cast<std::ptrdiff_t>(validCount)),
                reader.m_blobs, nullptr);
            if (!prefix) return std::unexpected(prefix.error());
            reader.m_commits = std::move(*prefix);
            return {};
        };
        // 损坏 marker 后仍有完整 marker：中间损坏，可写打开拒绝修复。
        if (writable && validCount + 1 < markers.size()) {
            return std::unexpected(Error{"log_corrupt", "corrupt commit in middle of log"});
        }
        if (writable && validCount < markers.size()) {
            auto trunc =
                truncateFile(markers[validCount].path.string(), markers[validCount].lineStart);
            if (!trunc) return std::unexpected(trunc.error());
        }
        auto prefixLoaded = loadPrefix();
        if (!prefixLoaded) return std::unexpected(prefixLoaded.error());
        if (writable) {
            const std::uint64_t cutoffSeq =
                validCount == 0 ? baseSeq : markers[validCount - 1].marker.seq;
            auto pruned = split::pruneRecordsAfter(sessionDir, cutoffSeq);
            if (!pruned) return std::unexpected(pruned.error());
        }
        reader.m_truncated = true;
        reader.m_corruptTail = true;
        return reader;
    }
    reader.m_commits = std::move(*reconstructed);
    if (writable) {
        const std::uint64_t cutoffSeq = markers.empty() ? baseSeq : markers.back().marker.seq;
        auto pruned = split::pruneRecordsAfter(sessionDir, cutoffSeq);
        if (!pruned) return std::unexpected(pruned.error());
    }
    if (writable && baseSeq > 0) {
        for (std::size_t s = 0; s < segments->size(); ++s) {
            if (segmentKept[s]) continue;
            std::error_code rmEc;
            std::filesystem::remove((*segments)[s].path, rmEc);
        }
    }
    return reader;
}

std::expected<LogReader, Error> LogReader::openReadOnly(std::string_view sessionDir,
                                                        LogConfig config) {
    (void)config;
    return openImpl(sessionDir, false);
}

std::expected<LogReader, Error> LogReader::openWritable(std::string_view sessionDir,
                                                        LogConfig config) {
    (void)config;
    return openImpl(sessionDir, true);
}

}  // namespace thinking::kernel
