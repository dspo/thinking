#include "kernel/log/writer.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

#include "kernel/common/chaos.h"
#include "kernel/common/io.h"
#include "kernel/log/reader.h"
#include "kernel/log/split.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

namespace {

std::expected<std::uint64_t, Error> maxSegmentIndex(const std::filesystem::path &dir) {
    std::uint64_t maxIndex = 0;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (!split::isMarkerFileName(name)) continue;
        const std::string digits = name.substr(8, name.size() - 12);
        bool allDigits = !digits.empty();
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
        maxIndex = std::max(maxIndex, index);
    }
    if (ec) return std::unexpected(Error{"io_error", "list segments: " + ec.message()});
    return maxIndex;
}

}  // namespace

LogWriter::~LogWriter() { close(); }

std::expected<std::unique_ptr<LogWriter>, Error> LogWriter::open(std::string_view sessionDir,
                                                                 LogConfig config) {
    return openInternal(sessionDir, config);
}

std::expected<std::unique_ptr<LogWriter>, Error> LogWriter::openInternal(
    std::string_view sessionDir, LogConfig config) {
    auto reader = LogReader::openWritable(sessionDir, config);
    if (!reader) return std::unexpected(reader.error());

    auto writer = std::make_unique<LogWriter>();
    writer->m_config = config;
    writer->m_sessionDir = std::string(sessionDir);
    writer->m_blobs = BlobStore(std::string(sessionDir), true);
    writer->m_header = reader->header();
    writer->m_baseSeq = reader->baseSeq();
    writer->m_existing = std::make_shared<std::vector<LogCommit>>(reader->takeCommits());
    writer->m_truncated = reader->truncated();
    writer->m_lock = reader->releaseLock();

    const std::filesystem::path dir(sessionDir);
    auto maxIndex = maxSegmentIndex(dir);
    if (!maxIndex) return std::unexpected(maxIndex.error());
    writer->m_segmentIndex = *maxIndex == 0 ? 1 : *maxIndex;
    const auto openResult = writer->openSegment(writer->m_segmentIndex);
    if (!openResult) return std::unexpected(openResult.error());
    return writer;
}

std::expected<void, Error> LogWriter::openSegment(std::uint64_t index) {
    if (m_fd >= 0) {
#if defined(_WIN32)
        ::_close(m_fd);
#else
        ::close(m_fd);
#endif
        m_fd = -1;
    }
    const std::string path =
        (std::filesystem::path(m_sessionDir) / segmentFileName(index)).string();
#if defined(_WIN32)
    const int fd =
        ::_open(path.c_str(), _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) {
        return std::unexpected(
            Error{"io_error", "open segment: " + std::system_category().message(errno)});
    }
    m_fd = fd;
    m_segmentIndex = index;
    struct _stat64 st{};
    if (::_fstat64(fd, &st) != 0) {
        const int err = errno;
        ::_close(fd);
        m_fd = -1;
        return std::unexpected(
            Error{"io_error", "stat segment: " + std::system_category().message(err)});
    }
    m_currentSize = static_cast<std::uint64_t>(st.st_size);
    return {};
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        return std::unexpected(
            Error{"io_error", std::string("open segment: ") + std::strerror(errno)});
    }
    m_fd = fd;
    m_segmentIndex = index;
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int err = errno;
        ::close(fd);
        m_fd = -1;
        return std::unexpected(
            Error{"io_error", std::string("stat segment: ") + std::strerror(err)});
    }
    m_currentSize = static_cast<std::uint64_t>(st.st_size);
    return {};
#endif
}

std::expected<void, Error> LogWriter::rollSegment() {
    const std::uint64_t nextIndex = m_segmentIndex + 1;
    return openSegment(nextIndex);
}

std::expected<void, Error> LogWriter::writeBatch(
    const std::vector<std::shared_ptr<Request>> &batch) {
    std::string buffer;
    auto flush = [this, &buffer]() -> std::expected<void, Error> {
        if (buffer.empty()) return {};
        chaosPoint("before_write");
        if (chaosEnabled("write_half")) {
            const std::string_view half(buffer.data(), buffer.size() / 2U);
            auto partial = writeAll(m_fd, half);
            if (!partial) return partial;
            chaosPoint("write_half");
        }
        auto written = writeAll(m_fd, buffer);
        if (!written) return written;
        chaosPoint("after_write_before_fsync");
        m_currentSize += buffer.size();
        buffer.clear();
        return {};
    };

    for (const auto &request : batch) {
        std::string one = request->line;
        one.push_back('\n');
        const std::size_t buffered = buffer.size();
        if (m_currentSize > 0 && m_currentSize + buffered + one.size() > m_config.segmentBytes) {
            auto flushed = flush();
            if (!flushed) return flushed;
            if (m_config.fsync) {
                auto synced = fsyncFd(m_fd);
                if (!synced) return synced;
            }
            chaosPoint("after_fsync");
            auto rolled = rollSegment();
            if (!rolled) return rolled;
        }
        buffer += one;
    }
    auto flushed = flush();
    if (!flushed) return flushed;
    if (m_config.fsync) {
        auto synced = fsyncFd(m_fd);
        if (!synced) return synced;
    }
    chaosPoint("after_fsync");
    return {};
}

std::expected<void, Error> LogWriter::appendCommit(std::string_view line) {
    std::string normalized(line);
    while (!normalized.empty() && normalized.back() == '\n') normalized.pop_back();
    if (normalized.empty()) return std::unexpected(Error{"invalid_op", "empty commit line"});
    auto parsedLine = parseJson(normalized);
    if (!parsedLine || !parsedLine->isObject()) {
        return std::unexpected(Error{"invalid_op", "commit line invalid JSON"});
    }
    const Json &lineObj = *parsedLine;
    const Json *seqField = lineObj.find("seq");
    const Json *tsField = lineObj.find("ts");
    const Json *crcField = lineObj.find("crc");
    const Json *opsField = lineObj.find("ops");
    if (seqField == nullptr || !seqField->isInt() || seqField->asInt() <= 0 || tsField == nullptr ||
        !tsField->isInt() || crcField == nullptr || !crcField->isString() || opsField == nullptr ||
        !opsField->isArray()) {
        return std::unexpected(Error{"invalid_op", "commit line envelope invalid"});
    }
    const std::uint64_t seq = static_cast<std::uint64_t>(seqField->asInt());
    const std::int64_t ts = tsField->asInt();
    Json descriptors;
    auto appended = split::appendOps(m_sessionDir, seq, *opsField, &descriptors);
    if (!appended) return std::unexpected(appended.error());
    auto marker = split::encodeMarker(seq, ts, crcField->asString(), descriptors);
    if (!marker) return std::unexpected(marker.error());
    normalized = *marker;

    auto request = std::make_shared<Request>();
    request->line = std::move(normalized);

    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_closed) return std::unexpected(Error{"io_error", "log writer closed"});
    m_pending.push_back(request);
    if (!m_flushing) {
        m_flushing = true;
        while (!m_pending.empty()) {
            std::vector<std::shared_ptr<Request>> batch(m_pending.begin(), m_pending.end());
            m_pending.clear();
            lock.unlock();
            const auto result = writeBatch(batch);
            lock.lock();
            for (const auto &item : batch) {
                item->result = result;
                item->done = true;
            }
            m_cv.notify_all();
            if (!result) {
                for (const auto &item : m_pending) {
                    item->result = result;
                    item->done = true;
                }
                m_pending.clear();
                m_cv.notify_all();
                break;
            }
        }
        m_flushing = false;
        m_cv.notify_all();
    }
    m_cv.wait(lock, [&request] { return request->done; });
    return request->result;
}

std::expected<void, Error> LogWriter::sync() {
    std::scoped_lock lock(m_mutex);
    if (m_closed || m_fd < 0) return std::unexpected(Error{"io_error", "log writer closed"});
    if (!m_config.fsync) return {};
    return fsyncFd(m_fd);
}

void LogWriter::close() {
    std::scoped_lock lock(m_mutex);
    if (m_closed) return;
    m_closed = true;
    if (m_fd >= 0) {
#if defined(_WIN32)
        ::_close(m_fd);
#else
        ::close(m_fd);
#endif
        m_fd = -1;
    }
    m_lock.reset();
}

std::uint64_t LogWriter::lastSeq() const {
    if (m_existing && !m_existing->empty()) return m_existing->back().seq;
    return m_baseSeq;
}

std::expected<void, Error> LogWriter::resetForBase(std::uint64_t baseSeq,
                                                   const SessionState &state) {
    std::scoped_lock lock(m_mutex);
    if (m_fd >= 0) {
#if defined(_WIN32)
        ::_close(m_fd);
#else
        ::close(m_fd);
#endif
        m_fd = -1;
    }
    std::error_code ec;
    const std::filesystem::path dir(m_sessionDir);
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        const std::string name = entry.path().filename().string();
        if (!split::isMarkerFileName(name)) continue;
        std::error_code rmEc;
        std::filesystem::remove(entry.path(), rmEc);
    }
    if (ec) return std::unexpected(Error{"io_error", "cleanup logs: " + ec.message()});
    auto resetData = split::resetCheckpoint(m_sessionDir, baseSeq, state);
    if (!resetData) return std::unexpected(resetData.error());
    m_baseSeq = baseSeq;
    m_existing = std::make_shared<std::vector<LogCommit>>();
    m_segmentIndex = 0;
    m_currentSize = 0;
    m_truncated = false;
    m_closed = false;
    return openSegment(1);
}

}  // namespace thinking::kernel
