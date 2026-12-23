#include "runtime/effect/fence.h"

#include <algorithm>
#include <filesystem>
#include <string>

#include "runtime/textfile/fs_ops.h"

namespace thinking::runtime {

std::expected<std::string, kernel::Error> resolvePath(std::string_view path, std::string_view cwd) {
    if (path.empty()) return std::unexpected(kernel::Error{"fs_error", "empty path"});
    std::string candidate(path);
    if (candidate[0] == '~') {
        auto expanded = thinking::fs::AbsolutePath(candidate);
        if (!expanded) return std::unexpected(kernel::Error{"fs_error", expanded.error()});
        return *expanded;
    }
    const std::filesystem::path p(candidate);
    if (p.is_relative()) {
        if (!cwd.empty()) candidate = (std::filesystem::path(cwd) / p).string();
    }
    auto absolute = thinking::fs::AbsolutePath(candidate);
    if (!absolute) return std::unexpected(kernel::Error{"fs_error", absolute.error()});
    return *absolute;
}

std::string canonicalForFence(std::string_view path) {
    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
    if (ec) return std::filesystem::path(path).lexically_normal().string();
    return canonical.lexically_normal().string();
}

bool pathWithinRoots(std::string_view canonicalPath, const std::vector<std::string> &roots) {
    const std::string target = canonicalForFence(canonicalPath);
    return std::ranges::any_of(roots, [&target](const std::string &root) {
        const std::string canonicalRoot = canonicalForFence(root);
        if (canonicalRoot == "/") return true;
        if (target == canonicalRoot) return true;
        return target.size() > canonicalRoot.size() && target.starts_with(canonicalRoot) &&
               target[canonicalRoot.size()] == '/';
    });
}

std::expected<void, kernel::Error> enforceWriteFence(const EffectContext &ctx,
                                                     std::string_view targetPath) {
    if (ctx.accessMode != "sandbox") return {};
    if (!pathWithinRoots(canonicalForFence(targetPath), ctx.writableRoots)) {
        return std::unexpected(kernel::Error{
            "fence_denied", "write outside writableRoots denied: " + std::string(targetPath)});
    }
    return {};
}

}  // namespace thinking::runtime
