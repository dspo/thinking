#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "kernel/common/json.h"
#include "kernel/recipe/recipe.h"
#include "kernel/state/doc.h"
#include "kernel/state/entry.h"

namespace thinking::kernel {

struct TaskRecord {
    std::string id;
    std::string name;
    std::string version;
    std::string status = "pending";
    std::string phase;
    std::optional<std::string> owner;
    std::optional<Json> checkpoint;
    std::vector<std::string> waitingOn;
    std::optional<std::int64_t> until;
    std::optional<Json> result;
    std::string error;
    std::string errorKind;
    std::vector<std::string> locks;
    int attempt = 0;
    std::uint64_t createdAt = 0;
    std::uint64_t updatedAt = 0;
};

struct EffectResult {
    bool ok = true;
    Json value;
    std::string error;
    bool uncertain = false;
    std::uint64_t at = 0;
};

struct EffectRecord {
    std::string key;
    std::string cls;
    std::string kind;
    bool hasIntent = false;
    Json args;
    std::uint64_t intentAt = 0;
    std::optional<EffectResult> result;
};

struct SignalRecord {
    std::string key;
    std::string name;
    std::int64_t version = 1;
    Json value;
    std::uint64_t seq = 0;
};

struct SessionState {
    std::uint64_t seq = 0;
    std::map<std::string, Entry> entries;
    std::vector<std::string> entryOrder;
    std::optional<std::string> head;
    std::map<std::string, DocRecord> docs;
    std::map<std::string, TaskRecord> tasks;
    std::map<std::string, EffectRecord> effects;
    std::map<std::string, SignalRecord> signals;
    std::map<std::string, RecipeRecord> recipes;
    std::map<std::string, std::int64_t> counters;
};

}  // namespace thinking::kernel
