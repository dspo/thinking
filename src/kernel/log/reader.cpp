#include "kernel/log/reader.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <utility>

#include "kernel/common/io.h"

namespace thinking::kernel {

namespace {

struct SegmentFile {
    std::uint64_t index = 0;
    std::filesystem::path path;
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
        if (!name.starts_with("log-") || !name.ends_with(".seg")) continue;
        const std::string digits = name.substr(4, name.size() - 8);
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

}  // namespace

std::expected<LogReader, Error> LogReader::openReadOnly(std::string_view sessionDir,
                                                        LogConfig config) {
    (void)config;
    auto header = readHeader(sessionDir);
    if (!header) return std::unexpected(header.error());
    if (header->format != kLogFormat) {
        return std::unexpected(Error{"unsupported_format", "future log format"});
    }
    auto segments = listSegments(std::filesystem::path(sessionDir));
    if (!segments) return std::unexpected(segments.error());
    auto base = readBaseSeq(sessionDir);
    if (!base) return std::unexpected(base.error());

    LogReader reader;
    reader.m_header = *header;
    reader.m_readOnly = true;
    reader.m_baseSeq = base->value_or(0);
    reader.m_blobs = BlobStore(std::string(sessionDir), false);
    std::uint64_t expectedSeq = reader.m_baseSeq + 1;

    for (std::size_t s = 0; s < segments->size(); ++s) {
        auto content = readSegment((*segments)[s].path);
        if (!content) return std::unexpected(content.error());
        std::size_t pos = 0;
        while (pos < content->size()) {
            const std::size_t nl = content->find('\n', pos);
            const bool hasNewline = nl != std::string::npos;
            const std::string_view line =
                std::string_view(*content).substr(pos, hasNewline ? nl - pos : std::string::npos);
            const std::size_t nextPos = hasNewline ? nl + 1 : content->size();
            auto decoded = hasNewline ? decodeCommitLine(line, &reader.m_blobs)
                                      : std::unexpected(Error{"log_corrupt", "missing newline"});
            if (decoded && decoded->seq <= reader.m_baseSeq) {
                pos = nextPos;
                continue;
            }
            if (!decoded || decoded->seq != expectedSeq) {
                bool laterData = nextPos < content->size();
                for (std::size_t later = s + 1; later < segments->size() && !laterData; ++later) {
                    std::error_code ec;
                    laterData = std::filesystem::file_size((*segments)[later].path, ec) > 0 && !ec;
                }
                reader.m_corruptTail = laterData;
                reader.m_truncated = true;
                return reader;
            }
            reader.m_commits.push_back(std::move(*decoded));
            ++expectedSeq;
            pos = nextPos;
        }
    }
    return reader;
}

std::expected<LogReader, Error> LogReader::openWritable(std::string_view sessionDir,
                                                        LogConfig config) {
    auto header = readHeader(sessionDir);
    if (!header) return std::unexpected(header.error());
    if (header->format != kLogFormat) {
        return std::unexpected(Error{"unsupported_format", "future log format"});
    }
    auto lock = WriteLock::acquire(sessionDir);
    if (!lock) return std::unexpected(lock.error());
    auto segments = listSegments(std::filesystem::path(sessionDir));
    if (!segments) return std::unexpected(segments.error());
    auto base = readBaseSeq(sessionDir);
    if (!base) return std::unexpected(base.error());

    LogReader reader;
    reader.m_header = *header;
    reader.m_readOnly = false;
    reader.m_lock = std::move(*lock);
    reader.m_baseSeq = base->value_or(0);
    reader.m_blobs = BlobStore(std::string(sessionDir), false);
    std::uint64_t expectedSeq = reader.m_baseSeq + 1;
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
            auto decoded = hasNewline ? decodeCommitLine(line, &reader.m_blobs)
                                      : std::unexpected(Error{"log_corrupt", "missing newline"});
            if (decoded && decoded->seq <= reader.m_baseSeq) {
                pos = nextPos;
                continue;
            }
            if (!decoded || decoded->seq != expectedSeq) {
                bool laterData = nextPos < content->size();
                for (std::size_t later = s + 1; later < segments->size() && !laterData; ++later) {
                    std::error_code ec;
                    const auto size = std::filesystem::file_size((*segments)[later].path, ec);
                    laterData = !ec && size > 0;
                }
                if (laterData) {
                    return std::unexpected(
                        Error{"log_corrupt", "invalid commit followed by non-empty data"});
                }
                // 尾部撕裂：截断到最后一个有效提交末尾；不写 warn 到日志。
                auto trunc = truncateFile((*segments)[s].path.string(), lineStart);
                if (!trunc) return std::unexpected(trunc.error());
                reader.m_truncated = true;
                static_cast<void>(config);
                return reader;
            }
            reader.m_commits.push_back(std::move(*decoded));
            segmentKept[s] = true;
            ++expectedSeq;
            pos = nextPos;
        }
    }
    if (reader.m_baseSeq > 0) {
        for (std::size_t s = 0; s < segments->size(); ++s) {
            if (segmentKept[s]) continue;
            std::error_code rmEc;
            std::filesystem::remove((*segments)[s].path, rmEc);
        }
    }
    return reader;
}

}  // namespace thinking::kernel
