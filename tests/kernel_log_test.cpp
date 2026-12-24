#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/common/json.h"
#include "kernel/log/format.h"
#include "kernel/log/reader.h"
#include "kernel/log/split.h"
#include "kernel/log/writer.h"

using thinking::kernel::arrayOf;
using thinking::kernel::createSessionDir;
using thinking::kernel::decodeCommitLine;
using thinking::kernel::encodeCommitLine;
using thinking::kernel::Error;
using thinking::kernel::Json;
using thinking::kernel::LogCommit;
using thinking::kernel::LogConfig;
using thinking::kernel::LogHeader;
using thinking::kernel::LogReader;
using thinking::kernel::LogWriter;
using thinking::kernel::objectOf;
using thinking::kernel::segmentFileName;

static int g_fail = 0;

static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string tempDir(const std::string &tag) {
    const auto dir = std::filesystem::temp_directory_path() / ("thinking-log-test-" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir.string();
}

static std::string readRaw(const std::filesystem::path &p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

static void writeRaw(const std::filesystem::path &p, std::string_view content) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

static Json sampleOps(int index) {
    return arrayOf(
        {objectOf({{"op", Json("entry")},
                   {"kind", Json("custom")},
                   {"body", objectOf({{"customType", Json("test")}, {"n", Json(index)}})}})});
}

static std::string makeCommit(std::uint64_t seq, int index = 0) {
    auto line =
        encodeCommitLine(seq, 1700000000000 + static_cast<std::int64_t>(seq), sampleOps(index));
    return line.value();
}

static std::string makeEmptyMarker(std::uint64_t seq) {
    const std::int64_t ts = 1700000000000 + static_cast<std::int64_t>(seq);
    const std::string crcInput =
        "{\"ops\":[],\"seq\":" + std::to_string(seq) + ",\"ts\":" + std::to_string(ts) + "}";
    auto marker = thinking::kernel::split::encodeMarker(
        seq, ts, thinking::kernel::xxh3_hex(crcInput), arrayOf({}));
    return marker.value();
}

static void makeSession(const std::string &dir,
                        const std::string &id = "0190f0e0-0000-7000-8000-000000000001") {
    check(createSessionDir(dir, LogHeader{1, id, 1700000000000}).has_value(), "log.session.create");
}

static void testWriteRead() {
    const std::string dir = tempDir("rw");
    makeSession(dir);
    {
        auto writer = LogWriter::open(dir, LogConfig{1U << 20U, true});
        check(writer.has_value(), "log.writer.open");
        check((*writer)->appendCommit(makeCommit(1, 1)).has_value(), "log.writer.append1");
        check((*writer)->appendCommit(makeCommit(2, 2) + "\n").has_value(), "log.writer.append2");
        check((*writer)->sync().has_value(), "log.writer.sync");
        check((*writer)->lastSeq() == 0, "log.writer.existing_seq0");
        (*writer)->close();
    }
    auto reader = LogReader::openReadOnly(dir);
    check(reader.has_value(), "log.reader.open");
    check(reader->header().sessionId == "0190f0e0-0000-7000-8000-000000000001",
          "log.reader.header");
    check(reader->commits().size() == 2, "log.reader.two_commits");
    check(reader->tailSeq() == 2, "log.reader.tail_seq");
    check(reader->commits()[0].seq == 1 && reader->commits()[1].seq == 2,
          "log.reader.seq_sequence");
    check(reader->commits()[0].ops.isArray() && reader->commits()[0].ops.asArray().size() == 1,
          "log.reader.ops_array");
    check(!reader->truncated(), "log.reader.not_truncated");

    // Reopen writable and append seq 3.
    {
        auto writer = LogWriter::open(dir);
        check(writer.has_value() && (*writer)->lastSeq() == 2, "log.writer.reopen_existing");
        check((*writer)->appendCommit(makeCommit(3, 3)).has_value(), "log.writer.append3");
        (*writer)->close();
    }
    auto reader2 = LogReader::openReadOnly(dir);
    check(reader2.has_value() && reader2->commits().size() == 3 && reader2->tailSeq() == 3,
          "log.reader.append_after_reopen");
}

static void testGroupCommit() {
    const std::string dir = tempDir("group");
    makeSession(dir);
    auto writer = LogWriter::open(dir);
    check(writer.has_value(), "log.group.open");
    constexpr int kThreads = 8;
    constexpr int kPerThread = 20;
    std::atomic<int> okCount{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&writer, &okCount, t] {
            for (int i = 0; i < kPerThread; ++i) {
                const std::uint64_t seq =
                    static_cast<std::uint64_t>(t) * kPerThread + static_cast<std::uint64_t>(i) + 1;
                auto line = encodeCommitLine(seq, 1700000000000, sampleOps(static_cast<int>(seq)));
                if (line && (*writer)->appendCommit(*line).has_value()) {
                    okCount.fetch_add(1);
                }
            }
        });
    }
    for (auto &thread : threads) thread.join();
    (*writer)->close();
    check(okCount.load() == kThreads * kPerThread, "log.group.all_appended");

    const auto segPath = std::filesystem::path(dir) / segmentFileName(1);
    const std::string raw = readRaw(segPath);
    std::size_t lines = 0;
    std::size_t start = 0;
    bool allValid = true;
    while (start < raw.size()) {
        const std::size_t nl = raw.find('\n', start);
        if (nl == std::string::npos) {
            allValid = false;
            break;
        }
        auto decoded =
            thinking::kernel::split::parseMarker(std::string_view(raw).substr(start, nl - start));
        if (!decoded) allValid = false;
        ++lines;
        start = nl + 1;
    }
    const std::string entriesRaw = readRaw(std::filesystem::path(dir) / "entries.log");
    const std::size_t entryLines =
        static_cast<std::size_t>(std::count(entriesRaw.begin(), entriesRaw.end(), '\n'));
    check(lines == static_cast<std::size_t>(kThreads) * static_cast<std::size_t>(kPerThread) &&
              allValid && entryLines == lines,
          "log.group.all_lines_complete");
}

static void testSegmentRoll() {
    const std::string dir = tempDir("roll");
    makeSession(dir);
    {
        auto writer = LogWriter::open(dir, LogConfig{400, true});
        check(writer.has_value(), "log.roll.open");
        for (std::uint64_t seq = 1; seq <= 12; ++seq) {
            check((*writer)->appendCommit(makeCommit(seq, static_cast<int>(seq))).has_value(),
                  "log.roll.append");
        }
        check((*writer)->currentSegmentIndex() >= 2, "log.roll.rolled");
        (*writer)->close();
    }
    std::vector<std::uint64_t> segIndexes;
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        const std::string name = entry.path().filename().string();
        if (name.starts_with("commits-") && name.ends_with(".log")) segIndexes.push_back(1);
    }
    check(segIndexes.size() >= 2, "log.roll.multiple_files");
    auto reader = LogReader::openReadOnly(dir);
    check(reader.has_value() && reader->commits().size() == 12 && reader->tailSeq() == 12,
          "log.roll.read_all");
}

static void testTornTail() {
    const std::string baseDir = tempDir("torn");
    makeSession(baseDir);
    {
        auto writer = LogWriter::open(baseDir);
        for (std::uint64_t seq = 1; seq <= 3; ++seq) {
            check((*writer)->appendCommit(makeCommit(seq, static_cast<int>(seq))).has_value(),
                  "log.torn.append");
        }
        (*writer)->close();
    }
    const auto seg = std::filesystem::path(baseDir) / segmentFileName(1);
    const std::string full = readRaw(seg);
    const std::size_t thirdLineStart = full.rfind('\n', full.size() - 2) + 1;
    const std::size_t thirdLineBytes = full.size() - thirdLineStart;

    // 逐字节截掉最后一条提交（含仅缺换行）。
    bool allDropped = true;
    for (std::size_t cut = 1; cut < thirdLineBytes; ++cut) {
        const std::string dir = tempDir("torn-cut-" + std::to_string(cut));
        std::filesystem::remove_all(dir);
        std::filesystem::copy(baseDir, dir, std::filesystem::copy_options::recursive);
        writeRaw(std::filesystem::path(dir) / segmentFileName(1),
                 std::string_view(full).substr(0, full.size() - cut));
        auto ro = LogReader::openReadOnly(dir);
        if (!ro || ro->commits().size() != 2 || !ro->truncated() || ro->tailSeq() != 2) {
            allDropped = false;
            break;
        }
        const std::string before = readRaw(std::filesystem::path(dir) / segmentFileName(1));
        {
            auto rw = LogReader::openWritable(dir);
            if (!rw || rw->commits().size() != 2 || !rw->truncated()) {
                allDropped = false;
                break;
            }
        }
        const std::string after = readRaw(std::filesystem::path(dir) / segmentFileName(1));
        if (after.size() != thirdLineStart || before.size() + cut != full.size()) {
            allDropped = false;
            break;
        }
        // 截断后可继续追加。
        auto writer = LogWriter::open(dir);
        if (!writer || !(*writer)->appendCommit(makeCommit(3, 3)).has_value()) {
            allDropped = false;
            break;
        }
        (*writer)->close();
        auto reread = LogReader::openReadOnly(dir);
        if (!reread || reread->commits().size() != 3 || reread->tailSeq() != 3) {
            allDropped = false;
            break;
        }
    }
    check(allDropped, "log.torn.every_byte_cut_readonly_and_writable");

    // 末尾垃圾行（无换行）。
    const std::string dir = tempDir("torn-junk");
    std::filesystem::remove_all(dir);
    std::filesystem::copy(baseDir, dir, std::filesystem::copy_options::recursive);
    std::filesystem::remove(std::filesystem::path(dir) / "write.lock");
    writeRaw(std::filesystem::path(dir) / segmentFileName(1),
             full + "{\"kind\":\"commit\",\"seq\":4");
    auto ro = LogReader::openReadOnly(dir);
    check(ro.has_value() && ro->commits().size() == 3 && ro->truncated(), "log.torn.junk_ro");
}

static void testCorruption() {
    const std::string dir = tempDir("corrupt");
    makeSession(dir);
    {
        auto writer = LogWriter::open(dir);
        check(writer.has_value(), "log.corrupt.seed_writer");
        for (std::uint64_t seq = 1; seq <= 3; ++seq) {
            check((*writer)->appendCommit(makeCommit(seq, static_cast<int>(seq))).has_value(),
                  "log.corrupt.seed_append");
        }
        (*writer)->close();
    }
    const auto seg = std::filesystem::path(dir) / segmentFileName(1);
    const std::string raw = readRaw(seg);
    std::vector<std::string> lines;
    {
        std::size_t pos = 0;
        while (pos < raw.size()) {
            const std::size_t nl = raw.find('\n', pos);
            if (nl == std::string::npos) break;
            lines.push_back(raw.substr(pos, nl - pos));
            pos = nl + 1;
        }
    }
    check(lines.size() == 3, "log.corrupt.seed_marker_lines");
    if (lines.size() != 3) return;
    const std::string line1 = lines[0];
    const std::string line2 = lines[1];
    const std::string line3 = lines[2];

    // 坏 crc 在中间：损坏第 2 行（改 crc 最后一个 hex 字符）。
    std::string badLine2 = line2;
    auto crcPos = badLine2.rfind("\"crc\":\"");
    if (crcPos != std::string::npos) {
        const std::size_t p = badLine2.find('"', crcPos + 7) - 1;
        badLine2[p] = badLine2[p] == '0' ? '1' : '0';
    }
    writeRaw(seg, line1 + "\n" + badLine2 + "\n" + line3 + "\n");
    auto ro = LogReader::openReadOnly(dir);
    check(ro.has_value() && ro->commits().size() == 1 && ro->truncated() && ro->corruptTail(),
          "log.corrupt.readonly_stops_at_first_invalid");
    {
        auto rw = LogReader::openWritable(dir);
        check(!rw.has_value() && rw.error().code == "log_corrupt",
              "log.corrupt.middle_writable_fails");
    }
    check(readRaw(seg) == line1 + "\n" + badLine2 + "\n" + line3 + "\n",
          "log.corrupt.failed_open_does_not_rewrite");

    // 坏 crc 在尾：只读止步、可写截断。
    writeRaw(seg, line1 + "\n" + line2 + "\n" + badLine2);
    auto roTail = LogReader::openReadOnly(dir);
    check(roTail.has_value() && roTail->commits().size() == 2 && roTail->truncated(),
          "log.corrupt.tail_ro_stops");
    {
        auto rwTail = LogReader::openWritable(dir);
        check(rwTail.has_value() && rwTail->commits().size() == 2 && rwTail->truncated(),
              "log.corrupt.tail_rw_truncates");
    }
    check(readRaw(seg) == line1 + "\n" + line2 + "\n", "log.corrupt.tail_file_truncated");

    // 空行在中间。
    writeRaw(seg, line1 + "\n\n" + line2 + "\n");
    check(!LogReader::openWritable(dir).has_value(), "log.corrupt.blank_middle_fails");
    auto roBlank = LogReader::openReadOnly(dir);
    check(roBlank.has_value() && roBlank->commits().size() == 1, "log.corrupt.blank_ro_stops");

    // seq 不连续（中间）：可写拒绝。
    const std::string skip = makeEmptyMarker(4);
    writeRaw(seg, line1 + "\n" + skip + "\n" + line3 + "\n");
    {
        auto rwSkip = LogReader::openWritable(dir);
        check(!rwSkip.has_value() && rwSkip.error().code == "log_corrupt",
              "log.corrupt.seq_gap_fails");
    }
    // seq 不连续（尾）：截断。
    writeRaw(seg, line1 + "\n" + line2 + "\n" + skip + "\n");
    {
        auto rwSkipTail = LogReader::openWritable(dir);
        check(rwSkipTail.has_value() && rwSkipTail->commits().size() == 2,
              "log.corrupt.seq_gap_tail_truncates");
    }
}

static void testLockAndReadonly() {
    const std::string dir = tempDir("lock");
    makeSession(dir);
    {
        auto writer = LogWriter::open(dir);
        check(writer.has_value(), "log.lock.first_open");
        auto second = LogWriter::open(dir);
        check(!second.has_value() && second.error().code == "session_busy",
              "log.lock.second_writer_busy");
        auto ro = LogReader::openReadOnly(dir);
        check(ro.has_value(), "log.lock.readonly_allowed_while_writing");
        (*writer)->close();
    }
    {
        auto writer2 = LogWriter::open(dir);
        check(writer2.has_value(), "log.lock.reacquire_after_close");
    }

    // 只读纯净：全新目录上 openReadOnly 不创建 write.lock。
    const std::string pureDir = tempDir("readonly-pure");
    makeSession(pureDir);
    auto ro = LogReader::openReadOnly(pureDir);
    check(ro.has_value(), "log.readonly.open");
    check(!std::filesystem::exists(std::filesystem::path(pureDir) / "write.lock"),
          "log.readonly.no_write_lock_created");
    auto w = LogReader::openWritable(pureDir);
    check(w.has_value(), "log.readonly.writable_lock_created");
}

static void testHeaderErrors() {
    const std::string dir = tempDir("header");
    auto missing = LogReader::openReadOnly(dir);
    check(!missing.has_value(), "log.header.missing_rejected");
    writeRaw(std::filesystem::path(dir) / "header.json",
             "{\"format\":2,\"sessionId\":\"x\",\"createdAt\":1}\n");
    auto unsupported = LogReader::openReadOnly(dir);
    check(!unsupported.has_value() && unsupported.error().code == "unsupported_format",
          "log.header.format2_fail_closed");
    writeRaw(std::filesystem::path(dir) / "header.json", "not json");
    auto corrupt = LogReader::openReadOnly(dir);
    check(!corrupt.has_value() && corrupt.error().code == "log_corrupt",
          "log.header.corrupt_fail_closed");
}

int main() {
    testWriteRead();
    testGroupCommit();
    testSegmentRoll();
    testTornTail();
    testCorruption();
    testLockAndReadonly();
    testHeaderErrors();
    return g_fail == 0 ? 0 : 1;
}
