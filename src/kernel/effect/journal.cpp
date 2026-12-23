#include "kernel/effect/journal.h"

#include <utility>

#include "kernel/common/chaos.h"
#include "kernel/common/ids.h"

namespace thinking::kernel {

const char *replayClassName(ReplayClass cls) noexcept {
    switch (cls) {
        case ReplayClass::Pure:
            return "pure";
        case ReplayClass::Idempotent:
            return "idempotent";
        case ReplayClass::AtMostOnce:
            return "atMostOnce";
    }
    return "pure";
}

ReplayClass parseReplayClass(const std::string &value) {
    if (value == "idempotent") return ReplayClass::Idempotent;
    if (value == "atMostOnce") return ReplayClass::AtMostOnce;
    return ReplayClass::Pure;
}

std::expected<ParsedEffectKey, Error> parseEffectKey(std::string_view key) {
    const std::size_t first = key.find(':');
    if (first == std::string_view::npos) {
        return std::unexpected(Error{"invalid_effect_key", "missing phase separator"});
    }
    const std::size_t second = key.find(':', first + 1);
    if (second == std::string_view::npos || key.find(':', second + 1) != std::string_view::npos) {
        return std::unexpected(Error{"invalid_effect_key", "expected task:phase:ordinal"});
    }
    const std::string_view task = key.substr(0, first);
    const std::string_view phase = key.substr(first + 1, second - first - 1);
    const std::string_view ordinal = key.substr(second + 1);
    if (task.empty() || phase.empty() || ordinal.empty()) {
        return std::unexpected(Error{"invalid_effect_key", "empty effect key component"});
    }
    std::uint64_t value = 0;
    for (const char c : ordinal) {
        if (c < '0' || c > '9') {
            return std::unexpected(Error{"invalid_effect_key", "ordinal must be digits"});
        }
        const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10U) {
            return std::unexpected(Error{"invalid_effect_key", "ordinal overflow"});
        }
        value = value * 10U + digit;
    }
    return ParsedEffectKey{std::string(task), std::string(phase), value};
}

EffectKeySequence::EffectKeySequence(std::string taskId, std::string phase)
    : m_taskId(std::move(taskId)), m_phase(std::move(phase)) {}

std::string EffectKeySequence::next() { return effectKey(m_taskId, m_phase, m_ordinal++); }

void EffectKeySequence::reset() { m_ordinal = 0; }

EffectJournal::EffectJournal(SessionState *state, EffectCommitFn commit, EffectPerformFn perform)
    : m_state(state), m_commit(std::move(commit)), m_perform(std::move(perform)) {}

std::expected<EffectCallResult, Error> EffectJournal::call(const std::string &key,
                                                           const std::string &kind,
                                                           const Json &args,
                                                           EffectCallOptions options) {
    if (m_state == nullptr) return std::unexpected(Error{"invalid_op", "no effect state"});
    const auto existingIt = m_state->effects.find(key);
    if (existingIt != m_state->effects.end() && existingIt->second.result) {
        const EffectRecord &record = existingIt->second;
        const EffectResult stored = record.result.value_or(EffectResult{});
        EffectCallResult result;
        result.ok = stored.ok;
        result.hit = true;
        result.uncertain = stored.uncertain;
        result.skipped = stored.uncertain && stored.error == "uncertain_skipped";
        result.value = stored.value;
        result.error = stored.error;
        result.key = key;
        result.kind = record.kind.empty() ? kind : record.kind;
        return result;
    }

    if (existingIt != m_state->effects.end() && existingIt->second.hasIntent) {
        const EffectRecord record = existingIt->second;
        const ReplayClass recordedClass = parseReplayClass(record.cls);
        if (recordedClass == ReplayClass::AtMostOnce) {
            if (options.onUncertain == OnUncertain::Retry) {
                return std::unexpected(
                    Error{"invalid_retry_on_at_most_once", "atMostOnce effect cannot be retried"});
            }
            const bool skip = options.onUncertain == OnUncertain::Skip;
            const std::string error = skip ? "uncertain_skipped" : "effect_uncertain";
            EffectOp resultOp;
            resultOp.phase = "result";
            resultOp.key = key;
            resultOp.ok = false;
            resultOp.error = error;
            resultOp.uncertain = true;
            auto committed = m_commit({Op{resultOp}});
            if (!committed) return std::unexpected(committed.error());
            EffectCallResult result;
            result.ok = false;
            result.uncertain = true;
            result.skipped = skip;
            result.error = error;
            result.key = key;
            result.kind = record.kind.empty() ? kind : record.kind;
            return result;
        }
        // pure/idempotent 遗留 intent：允许安全重试。
        auto executed = m_perform(record.kind.empty() ? kind : record.kind, record.args, key);
        EffectOp resultOp;
        resultOp.phase = "result";
        resultOp.key = key;
        resultOp.ok = executed.ok;
        if (executed.ok) {
            resultOp.hasValue = true;
            resultOp.value = executed.value;
        } else {
            resultOp.error = executed.error;
        }
        auto committed = m_commit({Op{resultOp}});
        if (!committed) return std::unexpected(committed.error());
        EffectCallResult result;
        result.ok = executed.ok;
        result.executed = true;
        result.value = executed.value;
        result.error = executed.error;
        result.key = key;
        result.kind = record.kind.empty() ? kind : record.kind;
        return result;
    }

    const bool atMostOnce = options.cls == ReplayClass::AtMostOnce;
    if (atMostOnce) {
        EffectOp intent;
        intent.phase = "intent";
        intent.key = key;
        intent.cls = replayClassName(options.cls);
        intent.kind = kind;
        intent.hasArgs = true;
        intent.args = args;
        auto committedIntent = m_commit({Op{intent}});
        if (!committedIntent) return std::unexpected(committedIntent.error());
        chaosPoint("mid_effect_after_intent");
    }

    auto executed = m_perform(kind, args, key);
    chaosPoint("mid_effect_before_result_commit");
    EffectOp resultOp;
    resultOp.phase = "result";
    resultOp.key = key;
    resultOp.ok = executed.ok;
    if (executed.ok) {
        resultOp.hasValue = true;
        resultOp.value = executed.value;
    } else {
        resultOp.error = executed.error;
    }
    auto committedResult = m_commit({Op{resultOp}});
    if (!committedResult) return std::unexpected(committedResult.error());

    EffectCallResult result;
    result.ok = executed.ok;
    result.executed = true;
    result.value = executed.value;
    result.error = executed.error;
    result.key = key;
    result.kind = kind;
    return result;
}

}  // namespace thinking::kernel
