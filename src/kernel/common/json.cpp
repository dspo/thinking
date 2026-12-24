#include "kernel/common/json.h"

#include <charconv>
#include <cstdio>
#include <utility>

namespace thinking::kernel {

namespace {

void appendEscaped(std::string &out, std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    std::size_t chunkStart = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char raw = text[i];
        const auto c = static_cast<unsigned char>(raw);
        if (raw != '"' && raw != '\\' && c >= 0x20U) continue;
        out.append(text.substr(chunkStart, i - chunkStart));
        if (raw == '"') {
            out += "\\\"";
        } else if (raw == '\\') {
            out += "\\\\";
        } else {
            out += "\\u00";
            out.push_back(kHex[c >> 4U]);
            out.push_back(kHex[c & 0x0FU]);
        }
        chunkStart = i + 1;
    }
    out.append(text.substr(chunkStart));
    out.push_back('"');
}

void appendCanonical(std::string &out, const Json &value) {
    if (value.isNull()) {
        out += "null";
    } else if (value.isBool()) {
        out += value.asBool() ? "true" : "false";
    } else if (value.isInt()) {
        out += std::to_string(value.asInt());
    } else if (value.isString()) {
        appendEscaped(out, value.asString());
    } else if (value.isArray()) {
        out.push_back('[');
        bool first = true;
        for (const auto &item : value.asArray()) {
            if (!first) out.push_back(',');
            first = false;
            appendCanonical(out, item);
        }
        out.push_back(']');
    } else {
        out.push_back('{');
        bool first = true;
        for (const auto &[key, item] : value.asObject()) {
            if (!first) out.push_back(',');
            first = false;
            appendEscaped(out, key);
            out.push_back(':');
            appendCanonical(out, item);
        }
        out.push_back('}');
    }
}

class Parser {
public:
    explicit Parser(std::string_view text) : m_text(text) {}

    std::expected<Json, Error> parse() {
        auto value = parseValue();
        if (!value) return value;
        skipWs();
        if (m_pos != m_text.size()) return fail("trailing data");
        return value;
    }

private:
    std::expected<Json, Error> fail(std::string_view message) const {
        return std::unexpected(
            Error{"invalid_json", std::string(message) + " at offset " + std::to_string(m_pos)});
    }

    void skipWs() {
        while (m_pos < m_text.size()) {
            const char c = m_text[m_pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++m_pos;
            } else {
                break;
            }
        }
    }

    bool consume(char expected) {
        if (m_pos < m_text.size() && m_text[m_pos] == expected) {
            ++m_pos;
            return true;
        }
        return false;
    }

    std::expected<Json, Error> parseValue() {
        skipWs();
        if (m_pos >= m_text.size()) return fail("unexpected end");
        const char c = m_text[m_pos];
        if (c == 'n') return parseLiteral("null", Json(nullptr));
        if (c == 't') return parseLiteral("true", Json(true));
        if (c == 'f') return parseLiteral("false", Json(false));
        if (c == '"') {
            auto s = parseString();
            if (!s) return std::unexpected(s.error());
            return Json(std::move(*s));
        }
        if (c == '[') return parseArray();
        if (c == '{') return parseObject();
        if (c == '-' || (c >= '0' && c <= '9')) return parseInteger();
        return fail("invalid value");
    }

    std::expected<Json, Error> parseLiteral(std::string_view literal, Json value) {
        if (m_text.substr(m_pos, literal.size()) != literal) return fail("invalid literal");
        m_pos += literal.size();
        return value;
    }

    static void appendUtf8(std::string &out, std::uint32_t cp) {
        if (cp <= 0x7FU) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFU) {
            out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else if (cp <= 0xFFFFU) {
            out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        }
    }

    std::expected<std::uint32_t, Error> parseHex4() {
        if (m_pos + 4 > m_text.size())
            return std::unexpected(Error{"invalid_json", "short unicode escape"});
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = m_text[m_pos++];
            value <<= 4U;
            if (c >= '0' && c <= '9') {
                value |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                value |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                value |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return std::unexpected(Error{"invalid_json", "bad unicode escape"});
            }
        }
        return value;
    }

    std::expected<std::string, Error> parseString() {
        if (!consume('"')) return std::unexpected(Error{"invalid_json", "expected string"});
        std::string out;
        while (m_pos < m_text.size()) {
            // 批量拷贝普通字符段，避免对长字符串逐字符 push_back。
            const std::size_t runStart = m_pos;
            while (m_pos < m_text.size()) {
                const char c = m_text[m_pos];
                if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20U) break;
                ++m_pos;
            }
            if (m_pos > runStart) out.append(m_text.substr(runStart, m_pos - runStart));
            if (m_pos >= m_text.size()) break;
            const char c = m_text[m_pos++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20U) {
                return std::unexpected(Error{"invalid_json", "raw control char in string"});
            }
            if (m_pos >= m_text.size())
                return std::unexpected(Error{"invalid_json", "short escape"});
            const char esc = m_text[m_pos++];
            switch (esc) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    auto cp = parseHex4();
                    if (!cp) return std::unexpected(cp.error());
                    if (*cp >= 0xD800U && *cp <= 0xDBFFU) {
                        if (m_pos + 2 > m_text.size() || m_text[m_pos] != '\\' ||
                            m_text[m_pos + 1] != 'u') {
                            return std::unexpected(Error{"invalid_json", "lone high surrogate"});
                        }
                        m_pos += 2;
                        auto low = parseHex4();
                        if (!low) return std::unexpected(low.error());
                        if (*low < 0xDC00U || *low > 0xDFFFU) {
                            return std::unexpected(Error{"invalid_json", "bad surrogate pair"});
                        }
                        *cp = 0x10000U + ((*cp - 0xD800U) << 10U) + (*low - 0xDC00U);
                    } else if (*cp >= 0xDC00U && *cp <= 0xDFFFU) {
                        return std::unexpected(Error{"invalid_json", "lone low surrogate"});
                    }
                    appendUtf8(out, *cp);
                    break;
                }
                default:
                    return std::unexpected(Error{"invalid_json", "bad escape"});
            }
        }
        return std::unexpected(Error{"invalid_json", "unterminated string"});
    }

    std::expected<Json, Error> parseInteger() {
        const std::size_t start = m_pos;
        if (consume('-') && m_pos >= m_text.size()) return fail("bad integer");
        if (m_pos >= m_text.size()) return fail("bad integer");
        if (m_text[m_pos] == '0') {
            ++m_pos;
            if (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9') {
                return fail("leading zero");
            }
        } else if (m_text[m_pos] >= '1' && m_text[m_pos] <= '9') {
            while (m_pos < m_text.size() && m_text[m_pos] >= '0' && m_text[m_pos] <= '9') {
                ++m_pos;
            }
        } else {
            return fail("bad integer");
        }
        if (m_pos < m_text.size() &&
            (m_text[m_pos] == '.' || m_text[m_pos] == 'e' || m_text[m_pos] == 'E')) {
            return fail("floating point not allowed");
        }
        std::int64_t value = 0;
        const auto *begin = m_text.data() + start;
        const auto *end = m_text.data() + m_pos;
        const auto result = std::from_chars(begin, end, value);
        if (result.ec != std::errc{} || result.ptr != end) return fail("integer out of range");
        return Json(value);
    }

    std::expected<Json, Error> parseArray() {
        consume('[');
        Json::Array arr;
        skipWs();
        if (consume(']')) return Json(std::move(arr));
        while (true) {
            auto item = parseValue();
            if (!item) return item;
            arr.push_back(std::move(*item));
            skipWs();
            if (consume(']')) break;
            if (!consume(',')) return fail("expected ','");
        }
        return Json(std::move(arr));
    }

    std::expected<Json, Error> parseObject() {
        consume('{');
        Json::Object obj;
        skipWs();
        if (consume('}')) return Json(std::move(obj));
        while (true) {
            skipWs();
            auto key = parseString();
            if (!key) return std::unexpected(key.error());
            skipWs();
            if (!consume(':')) return fail("expected ':'");
            auto value = parseValue();
            if (!value) return value;
            if (obj.contains(*key)) return fail("duplicate object key");
            obj.emplace(std::move(*key), std::move(*value));
            skipWs();
            if (consume('}')) break;
            if (!consume(',')) return fail("expected ','");
        }
        return Json(std::move(obj));
    }

    std::string_view m_text;
    std::size_t m_pos = 0;
};

}  // namespace

std::string canonical(const Json &value) {
    std::string out;
    appendCanonical(out, value);
    return out;
}

std::expected<Json, Error> parseJson(std::string_view text) {
    Parser parser(text);
    return parser.parse();
}

bool jsonIntEquals(const Json &value, std::int64_t expected) {
    return value.isInt() && value.asInt() == expected;
}

}  // namespace thinking::kernel
