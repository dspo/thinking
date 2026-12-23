#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"
#include "runtime/js/limits.h"
#include "runtime/js/step.h"

namespace thinking::runtime::js {

struct JsRuntimeStats {
    std::uint64_t runtimesCreated = 0;
    std::uint64_t runtimesDisposed = 0;
    std::uint64_t contextsCreated = 0;
    std::uint64_t contextsDisposed = 0;
};

class JsPool {
public:
    explicit JsPool(JsLimits limits = {});
    ~JsPool();
    JsPool(const JsPool &) = delete;
    JsPool &operator=(const JsPool &) = delete;
    JsPool(JsPool &&) = delete;
    JsPool &operator=(JsPool &&) = delete;

    [[nodiscard]] std::expected<kernel::Json, kernel::Error> eval(
        const std::string &source, const kernel::Json &contextData = kernel::Json::object(),
        std::int64_t nowMs = 0);
    [[nodiscard]] std::expected<JsStepOutput, kernel::Error> runStep(
        const JsStepRequest &request, const JsStepCallbacks &callbacks = {});
    [[nodiscard]] std::expected<kernel::Json, kernel::Error> evalModule(
        const std::string &source, const JsStepCallbacks &callbacks = {}, std::int64_t nowMs = 0);
    [[nodiscard]] JsRuntimeStats stats() const;
    [[nodiscard]] std::vector<std::uint64_t> classIds() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace thinking::runtime::js
