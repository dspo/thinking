#pragma once

inline constexpr int THINKING_VERSION_MAJOR = 0;
inline constexpr int THINKING_VERSION_MINOR = 1;
inline constexpr int THINKING_VERSION_PATCH = 0;
inline constexpr const char *THINKING_VERSION = "0.1.0";
inline constexpr int THINKING_C_ABI_VERSION = 1;
inline constexpr int THINKING_LOG_FORMAT_VERSION = 1;

namespace thinking {
inline constexpr int kVersionMajor = THINKING_VERSION_MAJOR;
inline constexpr int kVersionMinor = THINKING_VERSION_MINOR;
inline constexpr int kVersionPatch = THINKING_VERSION_PATCH;
inline constexpr const char *kVersion = THINKING_VERSION;
inline constexpr int kCApiVersion = THINKING_C_ABI_VERSION;
}  // namespace thinking
