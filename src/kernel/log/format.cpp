#include "kernel/log/format.h"

#include <filesystem>
#include <format>
#include <string>
#include <utility>

#include "kernel/common/hash.h"
#include "kernel/common/io.h"

namespace thinking::kernel {

std::expected<LogHeader, Error> readHeader(std::string_view sessionDir) {
    const std::string path = std::string(sessionDir) + "/header.json";
    auto text = readWholeFile(path);
    if (!text) {
        if (!std::filesystem::exists(sessionDir)) {
            return std::unexpected(Error{"not_found", "session directory not found"});
        }
        if (!std::filesystem::exists(path)) {
            return std::unexpected(Error{"not_found", "header.json not found"});
        }
        return std::unexpected(text.error());
    }
    auto parsed = parseJson(*text);
    if (!parsed) {
        return std::unexpected(Error{"log_corrupt", "header.json invalid JSON"});
    }
    const Json *format = parsed->find("format");
    const Json *sessionId = parsed->find("sessionId");
    const Json *createdAt = parsed->find("createdAt");
    if (!format || !format->isInt() || !sessionId || !sessionId->isString() || !createdAt ||
        !createdAt->isInt()) {
        return std::unexpected(Error{"log_corrupt", "header.json missing fields"});
    }
    if (format->asInt() < 0) {
        return std::unexpected(Error{"log_corrupt", "negative log format"});
    }
    if (sessionId->asString().empty()) {
        return std::unexpected(Error{"log_corrupt", "empty sessionId"});
    }
    return LogHeader{static_cast<int>(format->asInt()), sessionId->asString(), createdAt->asInt()};
}

std::expected<std::optional<std::uint64_t>, Error> readBaseSeq(std::string_view sessionDir) {
    const std::filesystem::path path = std::filesystem::path(sessionDir) / "base.json";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) return std::unexpected(Error{"io_error", "stat base.json: " + ec.message()});
        return std::optional<std::uint64_t>{};
    }
    auto text = readWholeFile(path.string());
    if (!text) return std::unexpected(text.error());
    auto parsed = parseJson(*text);
    if (!parsed || !parsed->isObject()) {
        return std::unexpected(Error{"log_corrupt", "base.json invalid"});
    }
    const Json *seq = parsed->find("seq");
    if (seq == nullptr || !seq->isInt() || seq->asInt() <= 0) {
        return std::unexpected(Error{"log_corrupt", "base.json seq invalid"});
    }
    return std::optional<std::uint64_t>(static_cast<std::uint64_t>(seq->asInt()));
}

std::expected<void, Error> writeBaseSeq(std::string_view sessionDir, std::uint64_t seq) {
    const Json marker = objectOf({{"seq", Json(static_cast<std::int64_t>(seq))}});
    const std::filesystem::path path = std::filesystem::path(sessionDir) / "base.json";
    return writeAtomicFile(path.string(), canonical(marker) + "\n");
}

std::expected<void, Error> writeHeader(std::string_view sessionDir, const LogHeader &header) {
    if (header.format < 0) {
        return std::unexpected(Error{"log_corrupt", "negative log format"});
    }
    const Json value = objectOf({{"format", Json(header.format)},
                                 {"sessionId", Json(header.sessionId)},
                                 {"createdAt", Json(header.createdAt)}});
    return writeAtomicFile(std::string(sessionDir) + "/header.json", canonical(value) + "\n");
}

std::expected<void, Error> createSessionDir(std::string_view sessionDir, const LogHeader &header) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(sessionDir), ec);
    if (ec) return std::unexpected(Error{"io_error", "create session dir: " + ec.message()});
    return writeHeader(sessionDir, header);
}

std::string segmentFileName(std::uint64_t index) { return std::format("commits-{:06}.log", index); }

std::expected<std::string, Error> encodeCommitLine(std::uint64_t seq, std::int64_t ts,
                                                   const Json &ops, const BlobStore *blobs) {
    if (!ops.isArray()) {
        return std::unexpected(Error{"invalid_op", "ops must be an array"});
    }
    Json wireOps = ops;
    if (blobs != nullptr) {
        auto encoded = blobs->encode(ops);
        if (!encoded) return std::unexpected(encoded.error());
        wireOps = std::move(*encoded);
    }
    const std::string opsText = canonical(wireOps);
    const std::string seqText = std::to_string(static_cast<std::int64_t>(seq));
    const std::string tsText = std::to_string(ts);
    std::string crcInput;
    crcInput.reserve(opsText.size() + seqText.size() + tsText.size() + 32);
    crcInput += "{\"ops\":";
    crcInput += opsText;
    crcInput += ",\"seq\":";
    crcInput += seqText;
    crcInput += ",\"ts\":";
    crcInput += tsText;
    crcInput.push_back('}');
    const std::string crc = xxh3_hex(crcInput);
    std::string line;
    line.reserve(opsText.size() + seqText.size() + tsText.size() + crc.size() + 64);
    line += "{\"crc\":\"";
    line += crc;
    line += "\",\"kind\":\"commit\",\"ops\":";
    line += opsText;
    line += ",\"seq\":";
    line += seqText;
    line += ",\"ts\":";
    line += tsText;
    line.push_back('}');
    return line;
}

std::expected<LogCommit, Error> decodeCommitLine(std::string_view line, const BlobStore *blobs) {
    auto parsed = parseJson(line);
    if (!parsed) {
        return std::unexpected(Error{"log_corrupt", "commit line invalid JSON"});
    }
    const Json &obj = *parsed;
    if (!obj.isObject()) {
        return std::unexpected(Error{"log_corrupt", "commit line not object"});
    }
    const Json *kind = obj.find("kind");
    const Json *seq = obj.find("seq");
    const Json *ts = obj.find("ts");
    const Json *ops = obj.find("ops");
    const Json *crc = obj.find("crc");
    if (!kind || !kind->isString() || kind->asString() != "commit") {
        return std::unexpected(Error{"log_corrupt", "unknown record kind"});
    }
    if (!seq || !seq->isInt() || seq->asInt() <= 0 || !ts || !ts->isInt() || !ops ||
        !ops->isArray() || !crc || !crc->isString()) {
        return std::unexpected(Error{"log_corrupt", "commit line missing or invalid fields"});
    }
    const std::int64_t seqValue = seq->asInt();
    const std::int64_t tsValue = ts->asInt();
    const std::string opsText = canonical(*ops);
    const std::string seqText = std::to_string(seqValue);
    const std::string tsText = std::to_string(tsValue);
    std::string crcInput;
    crcInput.reserve(opsText.size() + seqText.size() + tsText.size() + 32);
    crcInput += "{\"ops\":";
    crcInput += opsText;
    crcInput += ",\"seq\":";
    crcInput += seqText;
    crcInput += ",\"ts\":";
    crcInput += tsText;
    crcInput.push_back('}');
    if (crc->asString() != xxh3_hex(crcInput)) {
        return std::unexpected(Error{"log_corrupt", "commit crc mismatch"});
    }
    Json resolved = *ops;
    if (blobs != nullptr) {
        auto decoded = blobs->decode(*ops);
        if (!decoded) return std::unexpected(decoded.error());
        resolved = std::move(*decoded);
    }
    return LogCommit{static_cast<std::uint64_t>(seqValue), tsValue, std::move(resolved), {}};
}

}  // namespace thinking::kernel
