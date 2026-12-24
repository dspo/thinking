#include "kernel/log/snapshot.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <string>
#include <utility>

#include "kernel/common/hash.h"
#include "kernel/common/io.h"
#include "kernel/state/fold.h"

namespace thinking::kernel {

namespace {

bool parseSnapshotSeq(std::string_view name, std::uint64_t *seq) {
    if (!name.starts_with("snap-") || !name.ends_with(".snap")) return false;
    const std::string digits(name.substr(5, name.size() - 10));
    if (digits.empty()) return false;
    std::uint64_t value = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') return false;
        value = value * 10U + static_cast<std::uint64_t>(c - '0');
    }
    *seq = value;
    return true;
}

}  // namespace

std::string snapshotFileName(std::uint64_t seq) { return std::format("snap-{}.snap", seq); }

std::expected<std::string, Error> encodeSnapshot(const LogHeader &header, const SessionState &state,
                                                 const BlobStore *blobs) {
    const Json stateJson = mutableStateToJson(state);
    const std::string stateHash = xxh3_hex(canonical(stateJson));
    const std::string entriesHash = entriesStateHash(state);
    Json wireState = stateJson;
    if (blobs != nullptr) {
        auto encoded = blobs->encode(stateJson);
        if (!encoded) return std::unexpected(encoded.error());
        wireState = std::move(*encoded);
    }
    const Json wrapper = objectOf({{"kind", Json("snapshot")},
                                   {"v", Json(1)},
                                   {"format", Json(header.format)},
                                   {"sessionId", Json(header.sessionId)},
                                   {"seq", Json(static_cast<std::int64_t>(state.seq))},
                                   {"stateHash", Json(stateHash)},
                                   {"entriesHash", Json(entriesHash)},
                                   {"state", std::move(wireState)}});
    return canonical(wrapper);
}

std::expected<void, Error> writeSnapshotFile(std::string_view sessionDir, const LogHeader &header,
                                             const SessionState &state,
                                             std::set<std::string> *referencedBlobs) {
    const BlobStore blobs(std::string(sessionDir), true);
    auto encoded = encodeSnapshot(header, state, &blobs);
    if (!encoded) return std::unexpected(encoded.error());
    if (referencedBlobs != nullptr) {
        auto parsed = parseJson(*encoded);
        if (parsed) {
            const Json *stateWire = parsed->find("state");
            if (stateWire != nullptr) *referencedBlobs = blobs.collectRefs(*stateWire);
        }
    }
    const std::string path =
        (std::filesystem::path(sessionDir) / snapshotFileName(state.seq)).string();
    return writeAtomicFile(path, *encoded);
}

std::expected<SnapshotData, Error> decodeSnapshot(const LogHeader &header, std::string_view text,
                                                  const BlobStore *blobs) {
    auto parsed = parseJson(text);
    if (!parsed) return std::unexpected(Error{"snapshot_mismatch", "snapshot invalid JSON"});
    const Json &obj = *parsed;
    if (!obj.isObject()) {
        return std::unexpected(Error{"snapshot_mismatch", "snapshot not object"});
    }
    const Json *kind = obj.find("kind");
    const Json *v = obj.find("v");
    const Json *format = obj.find("format");
    const Json *sessionId = obj.find("sessionId");
    const Json *seq = obj.find("seq");
    const Json *hash = obj.find("stateHash");
    const Json *entriesHash = obj.find("entriesHash");
    const Json *stateJson = obj.find("state");
    if (!kind || !kind->isString() || kind->asString() != "snapshot" || !v || !v->isInt() ||
        v->asInt() != 1 || !format || !format->isInt() || format->asInt() != header.format ||
        !sessionId || !sessionId->isString() || sessionId->asString() != header.sessionId || !seq ||
        !seq->isInt() || seq->asInt() < 0 || !hash || !hash->isString() || !entriesHash ||
        !entriesHash->isString() || !stateJson || !stateJson->isObject()) {
        return std::unexpected(Error{"snapshot_mismatch", "snapshot envelope invalid"});
    }
    Json resolvedState = *stateJson;
    if (blobs != nullptr) {
        auto resolved = blobs->decode(*stateJson);
        if (!resolved) return std::unexpected(resolved.error());
        resolvedState = std::move(*resolved);
    }
    const std::string expectedHash = xxh3_hex(canonical(resolvedState));
    if (hash->asString() != expectedHash) {
        return std::unexpected(Error{"snapshot_mismatch", "snapshot stateHash mismatch"});
    }
    auto state = mutableStateFromJson(resolvedState);
    if (!state) return std::unexpected(Error{"snapshot_mismatch", "snapshot state invalid"});
    const std::uint64_t seqValue = static_cast<std::uint64_t>(seq->asInt());
    if (state->seq != seqValue) {
        return std::unexpected(Error{"snapshot_mismatch", "snapshot seq mismatch"});
    }
    return SnapshotData{seqValue, expectedHash, entriesHash->asString(), std::move(*state)};
}

std::expected<SnapshotData, Error> readSnapshotFile(std::string_view sessionDir,
                                                    const LogHeader &header, std::uint64_t seq) {
    const std::string path = (std::filesystem::path(sessionDir) / snapshotFileName(seq)).string();
    auto text = readWholeFile(path);
    if (!text) return std::unexpected(text.error());
    const BlobStore blobs(std::string(sessionDir), false);
    auto decoded = decodeSnapshot(header, *text, &blobs);
    if (!decoded) return std::unexpected(decoded.error());
    if (decoded->seq != seq) {
        return std::unexpected(Error{"snapshot_mismatch", "snapshot filename seq mismatch"});
    }
    return decoded;
}

std::vector<std::uint64_t> listSnapshotSeqs(std::string_view sessionDir) {
    std::vector<std::uint64_t> seqs;
    std::error_code ec;
    for (const auto &entry :
         std::filesystem::directory_iterator(std::filesystem::path(sessionDir), ec)) {
        if (ec) break;
        std::uint64_t seq = 0;
        if (parseSnapshotSeq(entry.path().filename().string(), &seq)) seqs.push_back(seq);
    }
    std::ranges::sort(seqs);
    seqs.erase(std::unique(seqs.begin(), seqs.end()), seqs.end());
    return seqs;
}

void cleanupSnapshots(std::string_view sessionDir, std::size_t keep) {
    auto seqs = listSnapshotSeqs(sessionDir);
    if (seqs.size() <= keep) return;
    const std::size_t removeCount = seqs.size() - keep;
    for (std::size_t i = 0; i < removeCount; ++i) {
        const std::string path =
            (std::filesystem::path(sessionDir) / snapshotFileName(seqs[i])).string();
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}

}  // namespace thinking::kernel
