#include "kernel/signal/approval_key.h"

#include <utility>

#include "kernel/signal/sha256.h"

namespace thinking::kernel {

std::string approvalDigest(const ApprovalDigestInput &input) {
    std::vector<std::string> paths = input.paths;
    std::ranges::sort(paths);
    Json::Array pathArray;
    pathArray.reserve(paths.size());
    for (const auto &path : paths) pathArray.emplace_back(path);
    const Json canonicalInput = objectOf(
        {{"tool", Json(input.tool)}, {"args", input.args}, {"paths", Json(std::move(pathArray))}});
    return sha256Hex(canonical(canonicalInput)).substr(0, 32);
}

std::string approvalKey(const ApprovalDigestInput &input) {
    return "approval:" + approvalDigest(input);
}

}  // namespace thinking::kernel
