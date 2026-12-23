#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "kernel/log/format.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

// 纯函数折叠：按提交序号严格递增解析 op 并顺序应用；任何非法 op 即 fail-closed。
[[nodiscard]] std::expected<SessionState, Error> fold(const LogHeader &header,
                                                      const std::vector<LogCommit> &commits);
[[nodiscard]] std::expected<SessionState, Error> fold(const std::vector<LogCommit> &commits);
[[nodiscard]] std::expected<SessionState, Error> foldFrom(const SessionState &initial,
                                                          const std::vector<LogCommit> &commits);

// 规范化状态序列化与哈希。
[[nodiscard]] Json stateToJson(const SessionState &state);
[[nodiscard]] std::string canonicalState(const SessionState &state);
[[nodiscard]] std::string stateHash(const SessionState &state);
[[nodiscard]] std::expected<SessionState, Error> stateFromJson(const Json &json);
[[nodiscard]] std::expected<SessionState, Error> deserializeState(std::string_view text);

}  // namespace thinking::kernel
