#pragma once

#include <concepts>
#include <cstdint>
#include <expected>
#include <map>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "kernel/common/error.h"

namespace thinking::kernel {

// 规范化 JSON 值：对象以 UTF-8 字节序排序的 map 保存；只允许整数（无浮点）。
class Json {
public:
    using Array = std::vector<Json>;
    using Object = std::map<std::string, Json>;
    using Value = std::variant<std::nullptr_t, bool, std::int64_t, std::string, Array, Object>;

    Json() : m_value(nullptr) {}
    explicit Json(std::nullptr_t) : m_value(nullptr) {}
    explicit Json(bool v) : m_value(v) {}
    explicit Json(int v) : m_value(static_cast<std::int64_t>(v)) {}
    explicit Json(std::int64_t v) : m_value(v) {}
    // LP64（Linux）上 long long 与 int64_t（long）是两个等秩整型，Json(1700LL)
    // 会在 int/int64_t 间二义；显式模板承接其它整型（含 long long/long）。
    template <typename T>
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool> && !std::is_same_v<T, int> &&
                 !std::is_same_v<T, std::int64_t>)
    explicit Json(T v) : m_value(static_cast<std::int64_t>(v)) {}
    explicit Json(std::string v) : m_value(std::move(v)) {}
    explicit Json(std::string_view v) : m_value(std::string(v)) {}
    explicit Json(const char *v) : m_value(std::string(v)) {}
    explicit Json(Array v) : m_value(std::move(v)) {}
    explicit Json(Object v) : m_value(std::move(v)) {}

    [[nodiscard]] bool isNull() const { return std::holds_alternative<std::nullptr_t>(m_value); }
    [[nodiscard]] bool isBool() const { return std::holds_alternative<bool>(m_value); }
    [[nodiscard]] bool isInt() const { return std::holds_alternative<std::int64_t>(m_value); }
    [[nodiscard]] bool isString() const { return std::holds_alternative<std::string>(m_value); }
    [[nodiscard]] bool isArray() const { return std::holds_alternative<Array>(m_value); }
    [[nodiscard]] bool isObject() const { return std::holds_alternative<Object>(m_value); }

    [[nodiscard]] bool asBool() const { return std::get<bool>(m_value); }
    [[nodiscard]] std::int64_t asInt() const { return std::get<std::int64_t>(m_value); }
    [[nodiscard]] const std::string &asString() const { return std::get<std::string>(m_value); }
    [[nodiscard]] const Array &asArray() const { return std::get<Array>(m_value); }
    [[nodiscard]] Array &asArray() { return std::get<Array>(m_value); }
    [[nodiscard]] const Object &asObject() const { return std::get<Object>(m_value); }
    [[nodiscard]] Object &asObject() { return std::get<Object>(m_value); }

    [[nodiscard]] const Json *find(std::string_view key) const {
        if (!isObject()) return nullptr;
        const auto &obj = asObject();
        const auto it = obj.find(std::string(key));
        return it == obj.end() ? nullptr : &it->second;
    }

    [[nodiscard]] bool operator==(const Json &other) const { return m_value == other.m_value; }

    [[nodiscard]] static Json object() { return Json(Object{}); }
    [[nodiscard]] static Json array() { return Json(Array{}); }

private:
    Value m_value;
};

[[nodiscard]] std::string canonical(const Json &value);

[[nodiscard]] std::expected<Json, Error> parseJson(std::string_view text);

[[nodiscard]] inline Json objectOf(std::initializer_list<std::pair<std::string, Json>> items) {
    Json::Object obj;
    for (const auto &[key, value] : items) {
        obj.insert_or_assign(key, value);
    }
    return Json(std::move(obj));
}

[[nodiscard]] inline Json arrayOf(std::initializer_list<Json> items) {
    Json::Array arr;
    for (const auto &item : items) {
        arr.push_back(item);
    }
    return Json(std::move(arr));
}

[[nodiscard]] bool jsonIntEquals(const Json &value, std::int64_t expected);

}  // namespace thinking::kernel
