// JSONL IO 原语：纯机制，无 pi/session 业务语义（architecture.md §18 M1-a）。
// 引擎只提供：跨线程/跨进程安全追加、整文件原子替换、读取、存在性；
// 持久化格式与策略（pi 风格 /  风格）由 JS 层定义。
#pragma once

#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace thinking::jsonl {

// 追加一行（自动补 '\n'；文件不存在则创建）。
// open(O_APPEND) + flock(LOCK_EX) + 单缓冲 write：线程间与进程间均不撕裂。
// 调用方保证 line 不含内嵌换行。
[[nodiscard]] std::expected<void, std::string> Append(const std::string &path,
                                                      std::string_view line);

// 读取全部行（不带行尾 '\n'；文件不存在 → 空向量，非错误）。
[[nodiscard]] std::expected<std::vector<std::string>, std::string> Read(const std::string &path);

// 整文件原子替换：同目录 mkstemp 临时文件 + fsync + rename(2)；
// 任一失败不留临时文件，目标文件保持原内容。
[[nodiscard]] std::expected<void, std::string> WriteAtomic(const std::string &path,
                                                           std::span<const char> content);

// 存在性检查（stat 出错一律视为不存在）。
[[nodiscard]] bool Exists(const std::string &path);

}  // namespace thinking::jsonl
