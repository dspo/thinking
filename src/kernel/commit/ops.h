#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::kernel {

struct EntryOp {
    std::string kind;
    Json body = Json::object();
    std::optional<std::string> parent;
};

struct DocOp {
    std::string name;
    int v = 1;
    Json value = Json::object();
};

// 存储层文档差分（不暴露给扩展）：{"r": 新值} 整体替换，或
// {"d": {key: 子差分}, "x": [删除 key]} 对象逐字段更新；{} 表示无变化。
struct DocPatchOp {
    std::string name;
    int v = 1;
    Json patch = Json::object();
};

struct TaskOp {
    std::string type;
    std::string id;
    std::optional<std::string> name;
    std::optional<std::string> version;
    std::optional<std::string> phase;
    std::optional<std::string> owner;
    std::optional<Json> checkpoint;
    std::vector<std::string> locks;
    std::vector<std::string> waitingOn;
    std::optional<std::int64_t> until;
    std::optional<Json> result;
    std::string error;
    std::optional<std::string> errorKind;
};

struct EffectOp {
    std::string phase;
    std::string key;
    // intent
    std::string cls;
    std::string kind;
    bool hasArgs = false;
    Json args;
    // result
    bool ok = true;
    bool hasValue = false;
    Json value;
    std::string error;
    bool uncertain = false;
};

struct SignalOp {
    std::string key;
    std::string name;
    std::int64_t version = 1;
    Json value;
};

struct RecipeOp {
    int v = 1;
    std::string model;
    std::string provider;
    std::string wire;
    std::string effort;
    Json sections = Json::array();
    Json tools = Json::array();
    Json toolDeltas = Json::array();
    Json cacheBreakpoints = Json::array();
    std::optional<std::string> contextHead;
    Json registrySnapshot = Json::array();
    std::string bodyHash;
    std::string url;
    Json headers = Json::array();
};

using Op = std::variant<EntryOp, DocOp, DocPatchOp, TaskOp, EffectOp, SignalOp, RecipeOp>;

struct CommitInfo {
    std::uint64_t seq = 0;
    std::vector<std::string> entryIds;
    std::vector<std::string> taskIds;
    std::string recipeId;
};

[[nodiscard]] std::expected<Op, Error> parseOp(const Json &json);
[[nodiscard]] std::expected<std::vector<Op>, Error> parseOps(const Json &array);
[[nodiscard]] Json opToJson(const Op &op);
[[nodiscard]] Json opsToJson(const std::vector<Op> &ops);
[[nodiscard]] Json diffDocPatch(const Json &oldValue, const Json &newValue);
[[nodiscard]] std::expected<Json, Error> applyDocPatch(const Json &oldValue, const Json &patch);

}  // namespace thinking::kernel
