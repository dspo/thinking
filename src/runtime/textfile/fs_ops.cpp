// 通用文件系统操作原语实现。接口见 fs_ops.h；错误一律 std::string（std::format 拼装）。
// std::filesystem 全部走 error_code 重载（无异常路径）；fstream RAII 关闭。
#include "runtime/textfile/fs_ops.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <system_error>

#include "runtime/boundary/ffi.h"
#include "runtime/textfile/hashline.h"

namespace thinking::fs {

namespace {

namespace fs = std::filesystem;

// file_time_type → Epoch 毫秒（不依赖各标准库对 file_clock::to_sys/clock_cast 的差异）。
[[nodiscard]] std::int64_t MtimeMs(const fs::file_time_type &tp) {
    const auto sys = std::chrono::system_clock::now() +
                     std::chrono::duration_cast<std::chrono::system_clock::duration>(
                         tp - fs::file_time_type::clock::now());
    return std::chrono::duration_cast<std::chrono::milliseconds>(sys.time_since_epoch()).count();
}

// 单路径元数据：status（跟随符号链接）+ size + mtime。调用方负责缺路径检测。
[[nodiscard]] FileInfo MakeInfo(const fs::path &p, std::error_code *ecPtr) {
    auto &ec = *ecPtr;
    FileInfo info;
    const fs::file_status st = fs::status(p, ec);
    if (ec) return info;
    info.is_dir = st.type() == fs::file_type::directory;
    info.is_file = st.type() == fs::file_type::regular;
    if (info.is_file) {
        const auto size = fs::file_size(p, ec);
        if (!ec) info.size = size;
        ec.clear();
    }
    const auto mtime = fs::last_write_time(p, ec);
    if (!ec) info.mtime_ms = MtimeMs(mtime);
    ec.clear();  // 个别字段失败不拖垮整体：保留已取到的字段
    return info;
}

// 缺路径统一错误文案。
[[nodiscard]] std::string NotFound(const std::string &path) {
    return std::format("not found: {}", path);
}

}  // namespace

std::expected<std::string, std::string> ReadFile(const std::string &path, std::int64_t offset,
                                                 std::int64_t limit) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        const int e = errno;
        return std::unexpected(std::format("open {}: {}", path, std::strerror(e)));
    }
    const std::istreambuf_iterator<char> first(f);
    const std::istreambuf_iterator<char> last;
    const std::string buf(first, last);  // 整文件读入（二进制原样，无转换）
    if (f.bad()) return std::unexpected(std::format("read {} failed", path));

    // 行切分（std::getline 语义：'\n' 分隔；末尾换行不产空行；'\r' 保留原样）
    std::vector<std::string_view> lines;
    for (size_t beg = 0; beg < buf.size();) {
        const size_t nl = buf.find('\n', beg);
        if (nl == std::string_view::npos) {
            lines.emplace_back(buf.data() + beg, buf.size() - beg);
            break;
        }
        lines.emplace_back(buf.data() + beg, nl - beg);
        beg = nl + 1;
    }

    // 行式切片：offset 跳行（负值按 0），limit<=0 = 到末尾
    const size_t start = offset <= 0 ? 0 : std::min(static_cast<size_t>(offset), lines.size());
    const size_t end = limit <= 0 || start >= lines.size()
                           ? lines.size()
                           : std::min(start + static_cast<size_t>(limit), lines.size());

    std::string out;
    for (size_t i = start; i < end; ++i) {
        if (i > start) out.push_back('\n');
        out.append(lines[i]);
    }
    return out;
}

std::expected<ReadFileTaggedResult, std::string> ReadFileTagged(const std::string &path,
                                                                std::int64_t offset,
                                                                std::int64_t limit) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        const int e = errno;
        return std::unexpected(std::format("open {}: {}", path, std::strerror(e)));
    }
    const std::istreambuf_iterator<char> first(f);
    const std::istreambuf_iterator<char> last;
    const std::string buf(first, last);
    if (f.bad()) return std::unexpected(std::format("read {} failed", path));

    std::vector<std::string_view> lines;
    for (size_t beg = 0; beg < buf.size();) {
        const size_t nl = buf.find('\n', beg);
        if (nl == std::string_view::npos) {
            lines.emplace_back(buf.data() + beg, buf.size() - beg);
            break;
        }
        lines.emplace_back(buf.data() + beg, nl - beg);
        beg = nl + 1;
    }
    const size_t start = offset <= 0 ? 0 : std::min(static_cast<size_t>(offset), lines.size());
    const size_t end = limit <= 0 || start >= lines.size()
                           ? lines.size()
                           : std::min(start + static_cast<size_t>(limit), lines.size());
    std::string out;
    for (size_t i = start; i < end; ++i) {
        if (i > start) out.push_back('\n');
        out.append(lines[i]);
    }
    return ReadFileTaggedResult{std::move(out), thinking::edit::Tag(buf), lines.size(),
                                thinking::edit::NormalizeToLf(buf)};
}

// 二进制整文件读取：先按普通文件 + 上限校验（防目录/超大文件），再一次性读入；
// 读后核对字节数（文件在读取期间缩短 → 错误；增长到上限之外由多读一个字节探知）。
std::expected<std::vector<std::uint8_t>, std::string> ReadBytes(const std::string &path,
                                                                std::size_t max_bytes) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        if (ec) return std::unexpected(std::format("stat {}: {}", path, ec.message()));
        return std::unexpected(std::format("not a regular file: {}", path));
    }
    const auto size = fs::file_size(path, ec);
    if (ec) return std::unexpected(std::format("stat {}: {}", path, ec.message()));
    if (size > max_bytes) {
        return std::unexpected(
            std::format("read_bytes {}: {} bytes exceeds cap {} bytes", path, size, max_bytes));
    }

    std::ifstream f(path, std::ios::binary);
    if (!f) {
        const int e = errno;
        return std::unexpected(std::format("open {}: {}", path, std::strerror(e)));
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(size));
    if (!buf.empty()) {
        f.read(boundary::ffi::mutableCharsOf(buf.data()), static_cast<std::streamsize>(buf.size()));
        if (static_cast<std::size_t>(f.gcount()) != buf.size()) {
            return std::unexpected(std::format("read {}: unexpected end of file", path));
        }
        if (f.peek() != std::char_traits<char>::eof()) {
            return std::unexpected(std::format("read {}: file changed while reading", path));
        }
    }
    if (f.bad()) return std::unexpected(std::format("read {} failed", path));
    return buf;
}

std::expected<void, std::string> WriteFile(const std::string &path, std::string_view content) {
    const fs::path target{path};
    std::error_code ec;
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);  // 已存在 → 成功（无 ec）
        if (ec)
            return std::unexpected(
                std::format("create {}: {}", target.parent_path().string(), ec.message()));
    }
    std::ofstream f(target, std::ios::binary | std::ios::trunc);
    if (!f) {
        const int e = errno;
        return std::unexpected(std::format("open {}: {}", path, std::strerror(e)));
    }
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!f.good()) return std::unexpected(std::format("write {} failed", path));
    return {};  // RAII 关闭
}

std::expected<bool, std::string> Exists(const std::string &path) {
    std::error_code ec;
    const bool ok = fs::exists(path, ec);
    if (ec) return std::unexpected(std::format("stat {}: {}", path, ec.message()));
    return ok;
}

std::expected<FileInfo, std::string> FileInfoOf(const std::string &path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        if (ec) return std::unexpected(std::format("stat {}: {}", path, ec.message()));
        return std::unexpected(NotFound(path));
    }
    return MakeInfo(fs::path{path}, &ec);
}

std::expected<std::vector<DirEntry>, std::string> ListDir(const std::string &path) {
    std::error_code ec;
    // 构造失败时 it 即 end；increment 出错同样落 end，循环后统一查 ec
    std::vector<DirEntry> entries;
    for (auto it = fs::directory_iterator(path, ec); it != fs::directory_iterator();
         it.increment(ec)) {
        DirEntry e;
        e.name = it->path().filename().string();
        e.info = MakeInfo(it->path(), &ec);
        if (ec) return std::unexpected(std::format("stat {}: {}", e.name, ec.message()));
        entries.push_back(std::move(e));
    }
    if (ec) return std::unexpected(std::format("list_dir {}: {}", path, ec.message()));
    std::sort(entries.begin(), entries.end(),
              [](const DirEntry &a, const DirEntry &b) { return a.name < b.name; });
    return entries;
}

std::expected<bool, std::string> CreateDir(const std::string &path) {
    std::error_code ec;
    const bool created = fs::create_directories(path, ec);
    if (ec) return std::unexpected(std::format("create_dir {}: {}", path, ec.message()));
    return created;  // 已存在目录 → false（成功，未新建）
}

std::expected<void, std::string> Remove(const std::string &path) {
    std::error_code ec;
    const bool found = fs::exists(path, ec);
    if (ec) return std::unexpected(std::format("stat {}: {}", path, ec.message()));
    if (!found) return {};     // 约定：缺路径 no-op 成功
    fs::remove_all(path, ec);  // 目录递归；文件/符号链接删除
    if (ec) return std::unexpected(std::format("remove {}: {}", path, ec.message()));
    return {};
}

std::expected<std::string, std::string> AbsolutePath(const std::string &path) {
    std::string p = path;
    if (!p.empty() && p.front() == '~' && (p.size() == 1 || p[1] == '/')) {
        const char *home = std::getenv("HOME");
        if (!home || !*home) return std::unexpected(std::format("expand {}: HOME unset", path));
        p = std::string(home) + p.substr(1);
    }
    std::error_code ec;
    const fs::path abs = fs::absolute(p, ec);  // 相对按进程 cwd 解析
    if (ec) return std::unexpected(std::format("absolute {}: {}", p, ec.message()));
    const fs::path canon = fs::weakly_canonical(abs, ec);  // 存在前缀解析 + 后缀归一
    if (ec) return std::unexpected(std::format("canonical {}: {}", p, ec.message()));
    return canon.string();
}

}  // namespace thinking::fs
