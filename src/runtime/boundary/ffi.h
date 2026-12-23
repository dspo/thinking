// BND-FFI：C/字节缓冲/指针令牌转换的唯一收口（AGENTS.instructions.md §2.4）。
// 业务文件不得散落 reinterpret_cast；跨 ABI 的字节/字符转换经本文件命名 helper。
#pragma once

#include <cstdint>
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
    return {reinterpret_cast<const std::uint8_t *>(data.begin()), data.size()};
}

template <typename T, typename... Args>
[[nodiscard]] T *createCallbackState(Args &&...args) {
    return new T(std::forward<Args>(args)...);
}

template <typename T>
void destroyCallbackState(T *state) noexcept {
    delete state;
}

}  // namespace thinking::boundary::ffi
