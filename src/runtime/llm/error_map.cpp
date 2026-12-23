#include "runtime/llm/error_map.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <vector>

namespace thinking::runtime::llm {

namespace {

std::string lower(std::string text) {
    std::ranges::transform(text, text.begin(), [](char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return text;
}

std::optional<std::string> stringField(const kernel::Json &obj, std::string_view key) {
    const kernel::Json *value = obj.find(key);
    if (value && value->isString()) return value->asString();
    return std::nullopt;
}

bool containsAnyLower(std::string_view text, const std::vector<std::string_view> &needles) {
    const std::string lowered = lower(std::string(text));
    return std::ranges::any_of(
        needles, [&lowered](std::string_view needle) { return lowered.contains(needle); });
}

}  // namespace

const char *errorClassName(ErrorClass cls) noexcept {
    switch (cls) {
        case ErrorClass::Retryable:
            return "retryable";
        case ErrorClass::Overflow:
            return "overflow";
        case ErrorClass::Fatal:
            return "fatal";
    }
    return "fatal";
}

std::string extractErrorCode(const kernel::Json &errorBody) {
    if (!errorBody.isObject()) return {};
    if (const kernel::Json *error = errorBody.find("error"); error && error->isObject()) {
        if (auto code = stringField(*error, "code"); code && !code->empty()) return *code;
        if (auto type = stringField(*error, "type"); type && !type->empty()) return *type;
    }
    if (auto code = stringField(errorBody, "code"); code && !code->empty()) return *code;
    if (auto type = stringField(errorBody, "type"); type && !type->empty()) return *type;
    return {};
}

ErrorClass classifyError(std::string_view message, std::optional<int> status,
                         std::optional<std::string_view> errorType, const kernel::Json *errorBody) {
    std::string code;
    if (errorType) code = lower(std::string(*errorType));
    if (code.empty() && errorBody != nullptr) code = lower(extractErrorCode(*errorBody));
    if (code.empty()) {
        // If the message itself carries an OpenAI/Anthropic JSON error body, extract it.
        auto parsed = kernel::parseJson(message);
        if (parsed && parsed->isObject()) code = lower(extractErrorCode(*parsed));
    }

    if (!code.empty()) {
        static const std::map<std::string, ErrorClass> kBusinessCodes = {
            {"insufficient_quota", ErrorClass::Fatal},
            {"context_length_exceeded", ErrorClass::Overflow},
            {"rate_limit_exceeded", ErrorClass::Retryable},
            {"server_error", ErrorClass::Retryable},
            {"invalid_api_key", ErrorClass::Fatal},
            {"account_deactivated", ErrorClass::Fatal},
            {"overloaded_error", ErrorClass::Retryable},
            {"rate_limit_error", ErrorClass::Retryable},
            {"api_error", ErrorClass::Retryable},
            {"authentication_error", ErrorClass::Fatal},
            {"permission_error", ErrorClass::Fatal},
            {"not_found_error", ErrorClass::Fatal},
            {"1308", ErrorClass::Fatal},
        };
        const auto it = kBusinessCodes.find(code);
        if (it != kBusinessCodes.end()) return it->second;
    }

    std::string combined(message);
    if (errorBody != nullptr) combined += " " + kernel::canonical(*errorBody);
    if (containsAnyLower(combined, {"maximum context", "prompt is too long", "prompt too long",
                                    "context length exceeded", "context_length_exceeded",
                                    "context window", "too many tokens", "token limit exceeded",
                                    "token limit reached", "context overflow"})) {
        return ErrorClass::Overflow;
    }
    if (containsAnyLower(combined, {"context contains", "exceeds context", "exceeded context",
                                    "exceeds the context", "context is too long"})) {
        return ErrorClass::Overflow;
    }

    if (status) {
        switch (*status) {
            case 408:
            case 409:
            case 425:
            case 429:
            case 500:
            case 502:
            case 503:
            case 504:
                return ErrorClass::Retryable;
            default:
                if (*status >= 400 && *status < 500) return ErrorClass::Fatal;
                break;
        }
    }
    return ErrorClass::Fatal;
}

bool marksStreamedOutput(const StreamEvent &event) {
    if (event.kind == StreamEventKind::ToolCallStart) return true;
    if (event.kind == StreamEventKind::TextDelta || event.kind == StreamEventKind::ThinkingDelta) {
        return !event.text.empty();
    }
    if (event.kind == StreamEventKind::ToolCallDelta) return !event.argumentsDelta.empty();
    return false;
}

bool shouldRetry(bool streamedOutput, ErrorClass cls, bool explicitHookRetry) {
    if (cls == ErrorClass::Overflow) return true;
    if (cls == ErrorClass::Fatal) return false;
    if (explicitHookRetry) return true;
    return !streamedOutput;
}

}  // namespace thinking::runtime::llm
