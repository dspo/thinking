// 通用文件系统操作原语（M2-a1）：ExecutionEnv 机制层（seam 形状移植自
// C++ 实现走 std::filesystem/fstream）。纯机制，无业务语义。
// 接口：可失败操作一律 std::expected<T, std::string>；缺文件/缺目录为错误，
// 由 JS 绑定层（fs_module.cpp）转成可捕获的 PlainError。remove 的缺路径是 no-op 成功。
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace thinking::fs {

// 文件元数据（含 mtimeMs/isFile）。
struct FileInfo {
    std::uintmax_t size = 0;
    std::int64_t mtime_ms = 0;  // Epoch 毫秒
    bool is_dir = false;
    bool is_file = false;
};

// 目录条目：FileInfo + 名字（不含路径前缀）。
struct DirEntry {
    std::string name;
    FileInfo info;
};

// 读文件（行式切片）：跳过 offset 行（负值按 0），取 limit 行（<=0 = 到末尾），
// 选中的行以 '\n' 连接。缺文件 → 错误。
[[nodiscard]] std::expected<std::string, std::string> ReadFile(const std::string &path,
                                                               std::int64_t offset = 0,
                                                               std::int64_t limit = 0);

// 带全文 tag 与总行数的行式切片（coding Read 用）：返回选中的分片内容、整文件
// hashline Tag 与总行数；journal 只记录分片与 tag，不重复落整文件。
struct ReadFileTaggedResult {
    std::string content;
    std::string tag;
    std::size_t total_lines = 0;
    // 整文件 LF 归一文本（仅 C++ 侧登记快照用；不返回给 JS/journal）。
    std::string normalized_text;
};
[[nodiscard]] std::expected<ReadFileTaggedResult, std::string> ReadFileTagged(
    const std::string &path, std::int64_t offset = 0, std::int64_t limit = 0);

// 二进制整文件读取缺省上限（16MiB）：图像/媒体字节不应无界读入内存。
inline constexpr std::size_t kDefaultMaxReadBytes = 16 << 20;

// 读文件原始字节（M16-c）：返回整文件内容（不做任何文本转换）。
// 缺文件 / 非普通文件 / 超过 max_bytes → 错误（调用方按可捕获错误面处理）。
[[nodiscard]] std::expected<std::vector<std::uint8_t>, std::string> ReadBytes(
    const std::string &path, std::size_t max_bytes = kDefaultMaxReadBytes);

// 写文件：覆盖写；自动创建父目录。content 原样落盘（不追加换行）。
[[nodiscard]] std::expected<void, std::string> WriteFile(const std::string &path,
                                                         std::string_view content);

// 存在性检查（stat 基础设施出错 → 错误；路径不存在 → false，非错误）。
[[nodiscard]] std::expected<bool, std::string> Exists(const std::string &path);

// 文件元数据；路径不存在 → 错误。
[[nodiscard]] std::expected<FileInfo, std::string> FileInfoOf(const std::string &path);

// 枚举目录（条目带元数据，按名字排序保证确定性）；缺目录 → 错误。
[[nodiscard]] std::expected<std::vector<DirEntry>, std::string> ListDir(const std::string &path);

// 递归创建目录；已存在 → 成功且返回 false（未新建），否则 true。
[[nodiscard]] std::expected<bool, std::string> CreateDir(const std::string &path);

// 删除文件或目录（目录递归 remove_all）；路径不存在 → no-op 成功（约定：不报错）。
[[nodiscard]] std::expected<void, std::string> Remove(const std::string &path);

// 绝对路径化：展开前导 '~'（HOME），相对路径按进程 cwd 解析，
// std::filesystem::absolute + weakly_canonical 归一（不存在后缀也合法）。
[[nodiscard]] std::expected<std::string, std::string> AbsolutePath(const std::string &path);

}  // namespace thinking::fs
