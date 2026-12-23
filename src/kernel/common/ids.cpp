#include "kernel/common/ids.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <random>

namespace thinking::kernel {

std::string entryId(std::uint64_t seq, std::uint64_t index) {
    return std::format("e-{}-{}", seq, index);
}

std::string taskId(std::uint64_t seq, std::uint64_t index) {
    return std::format("t-{}-{}", seq, index);
}

std::string recipeId(std::uint64_t seq, std::uint64_t index) {
    return std::format("r-{}-{}", seq, index);
}

std::string effectKey(std::string_view taskId, std::string_view phase, std::uint64_t ordinal) {
    return std::format("{}:{}:{}", taskId, phase, ordinal);
}

bool isValidSemver(std::string_view version) {
    std::size_t pos = 0;
    for (int part = 0; part < 3; ++part) {
        const std::size_t start = pos;
        while (pos < version.size() && std::isdigit(static_cast<unsigned char>(version[pos]))) {
            ++pos;
        }
        if (pos == start) return false;
        if (part < 2) {
            if (pos >= version.size() || version[pos] != '.') return false;
            ++pos;
        }
    }
    return pos == version.size();
}

bool isValidExtensionName(std::string_view name) {
    if (name.empty()) return false;
    if (name[0] < 'a' || name[0] > 'z') return false;
    return std::ranges::all_of(
        name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

bool isValidDocName(std::string_view name) {
    if (name.empty()) return false;
    if (name[0] < 'a' || name[0] > 'z') return false;
    return std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    });
}

std::string uuidv7(std::int64_t tsMs) {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    std::array<std::uint8_t, 16> bytes{};
    const auto stamp = static_cast<std::uint64_t>(tsMs);
    bytes[0] = static_cast<std::uint8_t>((stamp >> 40U) & 0xFFU);
    bytes[1] = static_cast<std::uint8_t>((stamp >> 32U) & 0xFFU);
    bytes[2] = static_cast<std::uint8_t>((stamp >> 24U) & 0xFFU);
    bytes[3] = static_cast<std::uint8_t>((stamp >> 16U) & 0xFFU);
    bytes[4] = static_cast<std::uint8_t>((stamp >> 8U) & 0xFFU);
    bytes[5] = static_cast<std::uint8_t>(stamp & 0xFFU);
    const std::uint64_t randA = rng();
    const std::uint64_t randB = rng();
    for (std::size_t i = 6; i < 16; ++i) {
        bytes[i] =
            static_cast<std::uint8_t>((i < 14 ? randA : randB) >> (8U * ((i - 6) % 8U)) & 0xFFU);
    }
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0FU) | 0x70U);
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3FU) | 0x80U);
    return std::format(
        "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-"
        "{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
        bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

}  // namespace thinking::kernel
