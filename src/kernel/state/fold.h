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
// 快照只存可变状态（docs/tasks/effects/signals/recipes/counters）；entry 由 entries.log 单独存。
[[nodiscard]] Json mutableStateToJson(const SessionState &state);
[[nodiscard]] Json entriesStateToJson(const SessionState &state);
[[nodiscard]] std::string canonicalState(const SessionState &state);
[[nodiscard]] std::string stateHash(const SessionState &state);
[[nodiscard]] std::string mutableStateHash(const SessionState &state);
[[nodiscard]] std::string entriesStateHash(const SessionState &state);
[[nodiscard]] std::expected<SessionState, Error> stateFromJson(const Json &json);
[[nodiscard]] std::expected<SessionState, Error> mutableStateFromJson(const Json &json);
[[nodiscard]] std::expected<SessionState, Error> entriesStateFromJson(const Json &json);
[[nodiscard]] std::expected<SessionState, Error> deserializeState(std::string_view text);

}  // namespace thinking::kernel
