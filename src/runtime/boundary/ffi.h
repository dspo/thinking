// BND-FFI：C/字节缓冲/指针令牌转换的唯一收口（AGENTS.instructions.md §2.4）。
// 业务文件不得散落 reinterpret_cast；跨 ABI 的字节/字符转换经本文件命名 helper。
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

namespace thinking::boundary::ffi {

template <typename T>
[[nodiscard]] char *mutableCharsOf(T *data) noexcept {
    return reinterpret_cast<char *>(data);
}

template <typename T>
[[nodiscard]] const char *charsOf(const T *data) noexcept {
    return reinterpret_cast<const char *>(data);
}

[[nodiscard]] inline std::span<const std::uint8_t> bytesOf(std::string_view data) noexcept {
    return {reinterpret_cast<const std::uint8_t *>(data.data()), data.size()};
}

template <typename T, typename... Args>
[[nodiscard]] T *createCallbackState(Args &&...args) {
    return new T(std::forward<Args>(args)...);
}

template <typename T>
void destroyCallbackState(T *state) noexcept {
    delete state;
}

// BND-FFI：C ABI 返回字符串的分配/释放收口（调用方用 thinking_free 释放）。
[[nodiscard]] inline char *dupCString(std::string_view text) {
    char *out =
        static_cast<char *>(std::malloc(text.size() + 1));  // NOLINT(cppcoreguidelines-no-malloc)
    if (out == nullptr) return nullptr;
    std::memcpy(out, text.data(), text.size());
    out[text.size()] = '\0';
    return out;
}

inline void freeCString(char *text) { std::free(text); }  // NOLINT(cppcoreguidelines-no-malloc)

}  // namespace thinking::boundary::ffi
