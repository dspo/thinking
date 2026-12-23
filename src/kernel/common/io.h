#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"

namespace thinking::kernel {

// 整文件原子替换：同目录临时文件 + 写满 + fsync + rename，父目录尽量 fsync。
[[nodiscard]] std::expected<void, Error> writeAtomicFile(std::string_view path,
                                                         std::string_view content);
[[nodiscard]] std::expected<std::string, Error> readWholeFile(std::string_view path);
[[nodiscard]] std::expected<std::vector<std::uint8_t>, Error> readWholeFileBytes(
    std::string_view path);

// 写满全部字节（处理 EINTR/部分写）。
[[nodiscard]] std::expected<void, Error> writeAll(int fd, std::string_view data);
[[nodiscard]] std::expected<void, Error> fsyncFd(int fd);
[[nodiscard]] std::expected<void, Error> fsyncDir(std::string_view dirPath);
[[nodiscard]] std::expected<void, Error> truncateFile(std::string_view path, std::uint64_t size);
[[nodiscard]] std::expected<std::uint64_t, Error> fileSize(std::string_view path);

}  // namespace thinking::kernel
