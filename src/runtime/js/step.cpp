#include "runtime/js/step.h"

#include <string>
#include <vector>

#include "kernel/task/transition.h"

namespace thinking::runtime::js {

std::expected<void, kernel::Error> validateOutcomeJson(const kernel::Json &outcome) {
    if (!outcome.isObject()) {
        return std::unexpected(kernel::Error{"invalid_outcome", "outcome must be object"});
    }
    const kernel::Json *kind = outcome.find("kind");
    if (!kind || !kind->isString()) {
        return std::unexpected(kernel::Error{"invalid_outcome", "outcome kind missing"});
    }
    const std::string &kindValue = kind->asString();
    if (kindValue != "done" && kindValue != "failed" && kindValue != "waiting" &&
        kindValue != "sleeping" && kindValue != "yield") {
        return std::unexpected(kernel::Error{"invalid_outcome", "unknown outcome kind"});
    }
    if (kindValue == "failed") {
        const kernel::Json *error = outcome.find("error");
        if (!error || !error->isString() || error->asString().empty()) {
            return std::unexpected(kernel::Error{"invalid_outcome", "failed requires error"});
        }
    }
    if (kindValue == "waiting") {
        const kernel::Json *waiting = outcome.find("waitingOn");
        if (!waiting || !waiting->isArray() || waiting->asArray().empty()) {
            return std::unexpected(
                kernel::Error{"invalid_outcome", "waiting requires non-empty waitingOn"});
        }
        for (const auto &item : waiting->asArray()) {
            if (!item.isString() || !kernel::isValidWaitingOnToken(item.asString())) {
                return std::unexpected(kernel::Error{"invalid_outcome", "invalid waitingOn token"});
            }
        }
    }
    if (kindValue == "sleeping") {
        const kernel::Json *until = outcome.find("until");
        if (!until || !until->isInt()) {
            return std::unexpected(
                kernel::Error{"invalid_outcome", "sleeping requires integer until"});
        }
    }
    if (const kernel::Json *nextPhase = outcome.find("nextPhase"); nextPhase) {
        if (!nextPhase->isString() || nextPhase->asString().empty()) {
            return std::unexpected(
                kernel::Error{"invalid_outcome", "nextPhase must be non-empty string"});
        }
    }
    if (const kernel::Json *phase = outcome.find("phase"); phase) {
        if (!phase->isString() || phase->asString().empty()) {
            return std::unexpected(
                kernel::Error{"invalid_outcome", "phase must be non-empty string"});
        }
    }
    if (const kernel::Json *checkpoint = outcome.find("checkpoint");
        checkpoint && !checkpoint->isObject() && !checkpoint->isNull()) {
        return std::unexpected(
            kernel::Error{"invalid_outcome", "checkpoint must be object or null"});
    }
    return {};
}

}  // namespace thinking::runtime::js
