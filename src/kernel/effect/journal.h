#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "kernel/common/error.h"
#include "kernel/effect/perform.h"
#include "kernel/state/state.h"

namespace thinking::kernel {

struct ParsedEffectKey {
    std::string taskId;
    std::string phase;
    std::uint64_t ordinal = 0;
};

[[nodiscard]] std::expected<ParsedEffectKey, Error> parseEffectKey(std::string_view key);

// 一次 step 执行内的 effect ordinal 序列（从 0 递增；重入 reset）。
class EffectKeySequence {
public:
    EffectKeySequence(std::string taskId, std::string phase);

    [[nodiscard]] std::string next();
    void reset();
    [[nodiscard]] std::size_t ordinal() const { return m_ordinal; }

private:
    std::string m_taskId;
    std::string m_phase;
    std::size_t m_ordinal = 0;
};

// 内核侧效应账本状态机：命中 / 执行 / intent→result / uncertain 分支。
class EffectJournal {
public:
    EffectJournal(SessionState *state, EffectCommitFn commit, EffectPerformFn perform);

    [[nodiscard]] std::expected<EffectCallResult, Error> call(const std::string &key,
                                                              const std::string &kind,
                                                              const Json &args,
                                                              EffectCallOptions options = {});

private:
    SessionState *m_state;
    EffectCommitFn m_commit;
    EffectPerformFn m_perform;
};

}  // namespace thinking::kernel
