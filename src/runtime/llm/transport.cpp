#include "runtime/llm/transport.h"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace thinking::runtime::llm {

namespace {

struct StreamCtx {
    const TransportRequest *request = nullptr;
    const TransportCallbacks *callbacks = nullptr;
    std::map<std::string, std::string> headers;
    std::size_t received = 0;
    bool overflow = false;
    bool cancelled = false;
    bool paused = false;
};

thread_local StreamCtx *g_ctx = nullptr;

std::string trim(std::string_view text) {
    std::size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) ++start;
    std::size_t end = text.size();
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
                           text[end - 1] == '\n')) {
        --end;
    }
    return std::string(text.substr(start, end - start));
}

std::string lower(std::string text) {
    std::ranges::transform(text, text.begin(), [](char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return text;
}

size_t writeCallback(char *ptr, size_t size, size_t nmemb, void *) {
    if (g_ctx == nullptr) return 0;
    const std::size_t count = size * nmemb;
    if (g_ctx->callbacks->paused && g_ctx->callbacks->paused()) {
        g_ctx->paused = true;
        return CURL_WRITEFUNC_PAUSE;
    }
    if (g_ctx->received + count > g_ctx->request->maxResponseBytes) {
        g_ctx->overflow = true;
        return 0;
    }
    g_ctx->received += count;
    if (g_ctx->callbacks->onData) {
        g_ctx->callbacks->onData(std::string_view(ptr, count));
    }
    return count;
}

size_t headerCallback(char *buffer, size_t size, size_t nitems, void *) {
    if (g_ctx == nullptr) return 0;
    const std::size_t count = size * nitems;
    const std::string_view chunk(buffer, count);
    std::size_t pos = 0;
    while (pos < chunk.size()) {
        const std::size_t newline = chunk.find('\n', pos);
        const std::string_view raw = newline == std::string_view::npos
                                         ? chunk.substr(pos)
                                         : chunk.substr(pos, newline - pos);
        const std::string line = trim(raw);
        pos = newline == std::string_view::npos ? chunk.size() : newline + 1;
        if (line.empty() || line.starts_with("HTTP/")) continue;
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = lower(trim(std::string_view(line).substr(0, colon)));
        const std::string value = trim(std::string_view(line).substr(colon + 1));
        if (!key.empty()) g_ctx->headers[key] = value;
    }
    return count;
}

int progressCallback(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    if (g_ctx != nullptr && g_ctx->callbacks->cancelled && g_ctx->callbacks->cancelled()) {
        return 1;
    }
    return 0;
}

}  // namespace

struct LlmTransport::Impl {
    CURLM *multi = nullptr;
    std::atomic<bool> shutdown{false};
    std::mutex mutex;

    static CURLM *makeMulti() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        return curl_multi_init();
    }
    Impl() : multi(makeMulti()) {}
    ~Impl() {
        if (multi != nullptr) curl_multi_cleanup(multi);
    }
};

LlmTransport::LlmTransport() : m_impl(std::make_unique<Impl>()) {}
LlmTransport::~LlmTransport() = default;

void LlmTransport::shutdown() { m_impl->shutdown.store(true); }
bool LlmTransport::isShutdown() const { return m_impl->shutdown.load(); }

std::expected<TransportResult, kernel::Error> LlmTransport::fetch(
    const TransportRequest &request, const TransportCallbacks &callbacks) {
    std::scoped_lock lock(m_impl->mutex);
    if (m_impl->shutdown.load()) {
        return std::unexpected(kernel::Error{"shutting_down", "transport shutting down"});
    }
    if (request.url.empty()) {
        return std::unexpected(kernel::Error{"llm_error", "url required"});
    }
    CURL *easy = curl_easy_init();
    if (easy == nullptr) {
        return std::unexpected(kernel::Error{"llm_error", "curl_easy_init failed"});
    }
    struct EasyCleanup {
        CURLM *multi;
        CURL *easy;
        ~EasyCleanup() {
            curl_multi_remove_handle(multi, easy);
            curl_easy_cleanup(easy);
        }
    } cleanup{m_impl->multi, easy};

    StreamCtx ctx;
    ctx.request = &request;
    ctx.callbacks = &callbacks;
    g_ctx = &ctx;
    struct Reset {
        ~Reset() { g_ctx = nullptr; }
    } reset;

    curl_easy_setopt(easy, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, static_cast<long>(request.timeoutMs));
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(std::min<std::int64_t>(request.timeoutMs, 10000)));
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, headerCallback);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, progressCallback);
    curl_easy_setopt(easy, CURLOPT_POST, 1L);
    curl_easy_setopt(easy, CURLOPT_POSTFIELDS, request.body.data());
    curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, static_cast<long>(request.body.size()));

    struct curl_slist *headerList = nullptr;
    for (const auto &header : request.headers) {
        headerList = curl_slist_append(headerList, header.c_str());
    }
    headerList = curl_slist_append(headerList, "Expect:");
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headerList);
    struct HeaderCleanup {
        struct curl_slist *list;
        ~HeaderCleanup() {
            if (list != nullptr) curl_slist_free_all(list);
        }
    } headerCleanup{headerList};

    if (curl_multi_add_handle(m_impl->multi, easy) != CURLM_OK) {
        return std::unexpected(kernel::Error{"llm_error", "curl_multi_add_handle failed"});
    }

    CURLcode result = CURLE_OK;
    bool completed = false;
    bool localCancel = false;
    bool pausedOnce = false;
    while (!completed) {
        if (m_impl->shutdown.load()) {
            curl_multi_remove_handle(m_impl->multi, easy);
            return std::unexpected(kernel::Error{"shutting_down", "transport shutting down"});
        }
        if ((callbacks.cancelled && callbacks.cancelled()) || ctx.cancelled) {
            localCancel = true;
            break;
        }
        const bool wantPause = callbacks.paused && callbacks.paused();
        if (wantPause) {
            curl_easy_pause(easy, CURLPAUSE_RECV);
            pausedOnce = true;
        } else if (pausedOnce) {
            curl_easy_pause(easy, CURLPAUSE_CONT);
            pausedOnce = false;
            ctx.paused = false;
        }
        int running = 0;
        if (curl_multi_perform(m_impl->multi, &running) != CURLM_OK) {
            result = CURLE_FAILED_INIT;
            break;
        }
        int messages = 0;
        while (CURLMsg *msg = curl_multi_info_read(m_impl->multi, &messages)) {
            if (msg->msg == CURLMSG_DONE && msg->easy_handle == easy) {
                result = msg->data.result;
                completed = true;
            }
        }
        if (completed) break;
        if (wantPause) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (curl_multi_poll(m_impl->multi, nullptr, 0, 20, nullptr) != CURLM_OK) {
            result = CURLE_FAILED_INIT;
            break;
        }
    }
    if (localCancel || (callbacks.cancelled && callbacks.cancelled())) {
        return std::unexpected(kernel::Error{"aborted", "aborted"});
    }
    if (ctx.overflow) {
        return std::unexpected(
            kernel::Error{"response_too_large", "stream response exceeds max bytes"});
    }
    if (result == CURLE_OPERATION_TIMEDOUT) {
        return std::unexpected(kernel::Error{"timeout", "stream timed out"});
    }
    if (result == CURLE_ABORTED_BY_CALLBACK) {
        return std::unexpected(kernel::Error{"aborted", "aborted"});
    }
    if (result != CURLE_OK) {
        return std::unexpected(kernel::Error{"llm_error", curl_easy_strerror(result)});
    }
    long status = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
    return TransportResult{status, std::move(ctx.headers)};
}

}  // namespace thinking::runtime::llm
