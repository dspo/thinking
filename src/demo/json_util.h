#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "kernel/common/json.h"

namespace thinking::tui {

using Json = thinking::kernel::Json;

inline const Json *field(const Json &value, std::string_view key) {
    return value.isObject() ? value.find(key) : nullptr;
}

inline std::string stringField(const Json &value, std::string_view key, std::string fallback = {}) {
    const Json *found = field(value, key);
    if (found != nullptr && found->isString()) return found->asString();
    return fallback;
}

inline std::int64_t intField(const Json &value, std::string_view key, std::int64_t fallback = 0) {
    const Json *found = field(value, key);
    if (found != nullptr && found->isInt()) return found->asInt();
    return fallback;
}

inline bool boolField(const Json &value, std::string_view key, bool fallback = false) {
    const Json *found = field(value, key);
    if (found != nullptr && found->isBool()) return found->asBool();
    return fallback;
}

inline std::string formatTokens(std::uint64_t value) {
    if (value >= 1'000'000ULL) {
        const std::uint64_t tenths = value / 100'000ULL;
        if (tenths % 10ULL == 0ULL) {
            return std::to_string(tenths / 10ULL) + "M";
        }
        return std::to_string(tenths / 10ULL) + "." + std::to_string(tenths % 10ULL) + "M";
    }
    if (value >= 1000ULL) {
        const std::uint64_t tenths = value / 100ULL;
        if (tenths >= 1000ULL || tenths % 10ULL == 0ULL) {
            return std::to_string(tenths / 10ULL) + "k";
        }
        return std::to_string(tenths / 10ULL) + "." + std::to_string(tenths % 10ULL) + "k";
    }
    return std::to_string(value);
}

inline std::string truncateText(std::string text, std::size_t maxChars, std::string_view suffix) {
    if (text.size() <= maxChars) return text;
    text.resize(maxChars);
    text.append(suffix);
    return text;
}

// 截断到 UTF-8 字符边界，避免复制到半个多字节字符。
inline std::string truncateUtf8(std::string_view text, std::size_t maxBytes) {
    if (text.size() <= maxBytes) return std::string(text);
    std::size_t size = maxBytes;
    while (size > 0 && (static_cast<unsigned char>(text[size]) & 0xC0U) == 0x80U) {
        --size;
    }
    return std::string(text.substr(0, size));
}

}  // namespace thinking::tui
