#include "kernel/recipe/projection.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace thinking::kernel {

namespace {

std::optional<Json> messageContent(const Json &body) {
    const Json *message = body.find("message");
    if (!message || !message->isObject()) return std::nullopt;
    const Json *content = message->find("content");
    if (!content) return std::nullopt;
    return *content;
}

void collectBlocks(const std::string &entryId, const Json &content,
                   std::vector<ToolDeltaBlock> *out) {
    if (!content.isArray()) return;
    for (const auto &block : content.asArray()) {
        if (!block.isObject()) continue;
        const Json *type = block.find("type");
        if (!type || !type->isString()) continue;
        if (type->asString() == "tool_addition" || type->asString() == "tool_removal") {
            out->push_back(ToolDeltaBlock{entryId, type->asString(), block});
        }
    }
}

}  // namespace

std::expected<Projection, Error> activeTranscript(const SessionState &state,
                                                  std::optional<std::string> head) {
    Projection projection;
    const std::optional<std::string> startHead = head ? head : state.head;
    if (!startHead) return projection;

    // 1) 从 head 沿 parent 回溯，遇 reset 截断（reset 本身不入上下文）。
    std::vector<std::string> chainReversed;
    std::set<std::string> visited;
    std::string cursor = *startHead;
    while (!cursor.empty()) {
        if (!visited.insert(cursor).second) {
            return std::unexpected(Error{"invalid_parent", "entry parent cycle"});
        }
        const auto it = state.entries.find(cursor);
        if (it == state.entries.end()) {
            return std::unexpected(Error{"invalid_parent", "entry not found"});
        }
        if (it->second.kind == "reset") break;
        chainReversed.push_back(cursor);
        cursor = it->second.parentId.value_or("");
    }
    std::vector<std::string> chain(chainReversed.rbegin(), chainReversed.rend());

    // 2) 最新 compaction（按链上顺序取最后一个）。
    std::size_t compactionIndex = chain.size();
    for (std::size_t i = chain.size(); i > 0; --i) {
        const auto &entry = state.entries.at(chain[i - 1]);
        if (entry.kind == "compaction") {
            compactionIndex = i - 1;
            break;
        }
    }
    std::vector<std::string> segment;
    if (compactionIndex < chain.size()) {
        const Entry &compactionEntry = state.entries.at(chain[compactionIndex]);
        const Json *summary = compactionEntry.body.find("summary");
        const Json *headId = compactionEntry.body.find("head");
        if (!summary || !summary->isString() || !headId || !headId->isString()) {
            return std::unexpected(Error{"invalid_compaction", "compaction body invalid"});
        }
        const std::string keepHead = headId->asString();
        const auto headIt = std::find(chain.begin(), chain.end(), keepHead);
        if (headIt == chain.end()) {
            return std::unexpected(
                Error{"invalid_compaction", "compaction head is not on active chain"});
        }
        projection.compaction =
            ProjectionCompaction{compactionEntry.id, summary->asString(), keepHead};
        projection.entries.push_back(ProjectedEntry{
            compactionEntry.id + "#summary",
            "system",
            objectOf({{"text", Json(summary->asString())}, {"synthetic", Json(true)}}),
            true,
            std::nullopt,
        });
        const auto headPos = static_cast<std::size_t>(headIt - chain.begin());
        for (std::size_t i = headPos; i < chain.size(); ++i) {
            if (i == compactionIndex) continue;
            segment.push_back(chain[i]);
        }
    } else {
        segment = chain;
    }

    // 3) 构建可见条目（排除元数据/不进上下文条目）。
    std::map<std::string, std::size_t> indexById;
    for (const auto &id : segment) {
        const Entry &entry = state.entries.at(id);
        if (entry.kind == "custom" || entry.kind == "usage" || entry.kind == "context_edit" ||
            entry.kind == "compaction") {
            continue;
        }
        indexById[entry.id] = projection.entries.size();
        projection.entries.push_back(
            ProjectedEntry{entry.id, entry.kind, entry.body, false, std::nullopt});
    }

    // 4) 顺序应用 context_edit（append-only 投影期替换/省略；多编辑幂等）。
    for (const auto &id : chain) {
        const Entry &entry = state.entries.at(id);
        if (entry.kind != "context_edit") continue;
        const Json *target = entry.body.find("target");
        if (!target || !target->isString()) {
            return std::unexpected(Error{"invalid_context_edit", "context_edit missing target"});
        }
        const bool omit = entry.body.find("omit") && entry.body.find("omit")->isBool() &&
                          entry.body.find("omit")->asBool();
        std::optional<std::string> replacement;
        if (const Json *rep = entry.body.find("replacement"); rep && rep->isString()) {
            replacement = rep->asString();
        }
        AppliedContextEdit applied;
        applied.editEntryId = entry.id;
        applied.target = target->asString();
        applied.omitted = omit;
        applied.replacementText = replacement;
        const auto it = indexById.find(applied.target);
        if (it != indexById.end()) {
            const std::size_t position = it->second;
            auto &projected = projection.entries[position];
            if (omit) {
                projected.replacementText.reset();
                projected.body = Json::object();
                projection.entries.erase(projection.entries.begin() +
                                         static_cast<std::ptrdiff_t>(position));
                indexById.erase(it);
                // 删除后重新建立后续索引。
                for (std::size_t i = position; i < projection.entries.size(); ++i) {
                    indexById[projection.entries[i].entryId] = i;
                }
            } else if (replacement) {
                projected.replacementText = replacement;
            }
        }
        projection.appliedEdits.push_back(std::move(applied));
    }
    return projection;
}

std::vector<ToolDeltaBlock> collectToolDeltas(const Projection &projection) {
    std::vector<ToolDeltaBlock> deltas;
    for (const auto &entry : projection.entries) {
        if (entry.kind == "user" || entry.kind == "assistant") {
            auto content = messageContent(entry.body);
            if (content) collectBlocks(entry.entryId, *content, &deltas);
        } else if (entry.kind == "tool_result") {
            if (const Json *content = entry.body.find("content"); content) {
                collectBlocks(entry.entryId, *content, &deltas);
            }
        }
    }
    return deltas;
}

}  // namespace thinking::kernel
