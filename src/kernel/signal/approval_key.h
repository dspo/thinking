#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "kernel/common/json.h"

namespace thinking::kernel {

struct ApprovalDigestInput {
    std::string tool;
    Json args = Json::object();
    std::vector<std::string> paths;
};

// digest = sha256(canonical({tool,args,paths(sorted)})) 前 32 hex。
[[nodiscard]] std::string approvalDigest(const ApprovalDigestInput &input);

// 审批 signal key = "approval:<digest>"。
[[nodiscard]] std::string approvalKey(const ApprovalDigestInput &input);

}  // namespace thinking::kernel
