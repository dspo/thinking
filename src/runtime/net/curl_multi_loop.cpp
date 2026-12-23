#include "runtime/net/curl_multi_loop.h"

#include <curl/curl.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace thinking::runtime::net {

namespace {

struct FetchContext {
    const NetRequest *request = nullptr;
    const NetDataFn *onData = nullptr;
    std::string body;
    std::map<std::string, std::string> headers;
    bool overflow = false;
    bool cancelled = false;
    CURLU *urlHandle = nullptr;
};

thread_local FetchContext *g_fetch = nullptr;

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
    if (g_fetch == nullptr) return 0;
    const size_t count = size * nmemb;
    if (g_fetch->body.size() + count > g_fetch->request->maxResponseBytes) {
        g_fetch->overflow = true;
        return 0;
    }
    g_fetch->body.append(ptr, count);
    if (g_fetch->onData != nullptr && *g_fetch->onData) {
        (*g_fetch->onData)(std::string_view(ptr, count));
    }
    return count;
}

size_t headerCallback(char *buffer, size_t size, size_t nitems, void *) {
    if (g_fetch == nullptr) return 0;
    const size_t count = size * nitems;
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
        if (!key.empty()) g_fetch->headers[key] = value;
    }
    return count;
}

int progressCallback(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    if (g_fetch != nullptr && g_fetch->cancelled) return 1;
    return 0;
}

std::string resolveLocation(std::string_view base, std::string_view location) {
    if (location.starts_with("http://") || location.starts_with("https://")) {
        return std::string(location);
    }
    const std::size_t schemeEnd = base.find("://");
    if (schemeEnd == std::string_view::npos) return std::string(location);
    const std::string scheme(base.substr(0, schemeEnd));
    if (location.starts_with("//")) return scheme + ":" + std::string(location);
    const std::size_t firstSlash = base.find('/', schemeEnd + 3);
    const std::string origin = firstSlash == std::string_view::npos
                                   ? std::string(base)
                                   : std::string(base.substr(0, firstSlash));
    if (location.starts_with("/")) return origin + std::string(location);
    const std::string_view basePath =
        firstSlash == std::string_view::npos ? std::string_view("/") : base.substr(firstSlash);
    const std::size_t lastSlash = basePath.rfind('/');
    return origin + std::string(basePath.substr(0, lastSlash + 1)) + std::string(location);
}

std::string schemeOf(std::string_view url) {
    const std::size_t pos = url.find("://");
    if (pos == std::string_view::npos) return {};
    std::string scheme(url.substr(0, pos));
    return lower(std::move(scheme));
}

}  // namespace

bool isHttpsToHttpDowngrade(std::string_view from, std::string_view to) {
    return schemeOf(from) == "https" && schemeOf(to) == "http";
}

struct CurlMultiLoop::Impl {
    NetDataFn onData;
    CURLM *multi = nullptr;

    static CURLM *makeMulti() {
#if defined(_WIN32)
        WSADATA wsaData{};
        (void)WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif
        curl_global_init(CURL_GLOBAL_DEFAULT);
        return curl_multi_init();
    }
    explicit Impl(NetDataFn callback) : onData(std::move(callback)), multi(makeMulti()) {}
    ~Impl() {
        if (multi != nullptr) curl_multi_cleanup(multi);
    }
};

CurlMultiLoop::CurlMultiLoop(NetDataFn onData)
    : m_impl(std::make_unique<Impl>(std::move(onData))) {}

CurlMultiLoop::~CurlMultiLoop() = default;

std::expected<NetResponse, kernel::Error> CurlMultiLoop::perform(
    const NetRequest &request, const std::function<bool()> &cancelled) {
    if (m_impl->multi == nullptr) {
        return std::unexpected(kernel::Error{"net_error", "libcurl unavailable"});
    }
    if (request.url.empty()) {
        return std::unexpected(kernel::Error{"net_error", "url required"});
    }
    std::string currentUrl = request.url;
    std::string method = request.method.empty() ? "GET" : lower(request.method);
    std::ranges::transform(method, method.begin(), [](char c) {
        return static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
    });
    std::optional<std::string> body = request.body;
    int redirects = 0;
    std::map<std::string, std::string> lastHeaders;
    std::string lastBody;
    int64_t lastStatus = 0;

    while (true) {
        FetchContext ctx;
        ctx.request = &request;
        ctx.onData = &m_impl->onData;
        ctx.body.clear();
        ctx.headers.clear();
        ctx.overflow = false;
        ctx.cancelled = cancelled && cancelled();
        g_fetch = &ctx;
        struct FetchReset {
            ~FetchReset() { g_fetch = nullptr; }
        } reset;

        CURL *easy = curl_easy_init();
        if (easy == nullptr) {
            return std::unexpected(kernel::Error{"net_error", "curl_easy_init failed"});
        }
        struct EasyGuard {
            CURL *handle;
            ~EasyGuard() { curl_easy_cleanup(handle); }
        } easyGuard{easy};
        curl_easy_setopt(easy, CURLOPT_URL, currentUrl.c_str());
        curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, static_cast<long>(request.timeoutMs));
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS,
                         static_cast<long>(std::min<std::int64_t>(request.timeoutMs, 10000)));
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, writeCallback);
        curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, headerCallback);
        curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, progressCallback);

        struct curl_slist *headerList = nullptr;
        for (const auto &line : request.headers)
            headerList = curl_slist_append(headerList, line.c_str());
        headerList = curl_slist_append(headerList, "Expect:");
        curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headerList);

        if (method == "HEAD") {
            curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
        } else if (method == "GET") {
            curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
        } else {
            curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, method.c_str());
            if (body) {
                curl_easy_setopt(easy, CURLOPT_POSTFIELDS, body->data());
                curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, static_cast<long>(body->size()));
            }
        }

        const CURLMcode addCode = curl_multi_add_handle(m_impl->multi, easy);
        if (addCode != CURLM_OK) {
            if (headerList != nullptr) curl_slist_free_all(headerList);
            return std::unexpected(kernel::Error{"net_error", curl_multi_strerror(addCode)});
        }

        CURLcode result = CURLE_OK;
        bool localCancel = false;
        while (true) {
            if (ctx.cancelled || (cancelled && cancelled())) {
                localCancel = true;
                ctx.cancelled = true;
                break;
            }
            int running = 0;
            const CURLMcode multiCode = curl_multi_perform(m_impl->multi, &running);
            if (multiCode != CURLM_OK) {
                result = CURLE_FAILED_INIT;
                break;
            }
            int messages = 0;
            while (CURLMsg *msg = curl_multi_info_read(m_impl->multi, &messages)) {
                if (msg->msg == CURLMSG_DONE && msg->easy_handle == easy) {
                    result = msg->data.result;
                }
            }
            if (running == 0) break;
            const CURLMcode pollCode = curl_multi_poll(m_impl->multi, nullptr, 0, 20, nullptr);
            if (pollCode != CURLM_OK) {
                result = CURLE_FAILED_INIT;
                break;
            }
        }
        curl_multi_remove_handle(m_impl->multi, easy);
        if (headerList != nullptr) curl_slist_free_all(headerList);

        if (localCancel) {
            return std::unexpected(kernel::Error{"aborted", "aborted"});
        }
        if (ctx.overflow) {
            return std::unexpected(
                kernel::Error{"response_too_large", "response exceeds max bytes"});
        }
        if (result == CURLE_OPERATION_TIMEDOUT) {
            return std::unexpected(kernel::Error{"timeout", "request timed out"});
        }
        if (result == CURLE_ABORTED_BY_CALLBACK) {
            return std::unexpected(kernel::Error{"aborted", "aborted"});
        }
        if (result != CURLE_OK) {
            return std::unexpected(kernel::Error{"net_error", curl_easy_strerror(result)});
        }
        long status = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
        lastStatus = status;
        lastHeaders = ctx.headers;
        lastBody = ctx.body;

        const bool redirectStatus =
            status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
        const auto locationIt = lastHeaders.find("location");
        if (!request.followRedirects || !redirectStatus || locationIt == lastHeaders.end()) {
            break;
        }
        ++redirects;
        if (redirects > 5) {
            return std::unexpected(kernel::Error{"too_many_redirects", "redirect limit exceeded"});
        }
        const std::string nextUrl = resolveLocation(currentUrl, locationIt->second);
        if (nextUrl.empty()) {
            return std::unexpected(kernel::Error{"net_error", "cannot resolve redirect location"});
        }
        if (isHttpsToHttpDowngrade(currentUrl, nextUrl)) {
            return std::unexpected(
                kernel::Error{"redirect_downgrade", "https to http redirect rejected"});
        }
        currentUrl = nextUrl;
        if (status == 303 || ((status == 301 || status == 302) && method == "POST")) {
            method = "GET";
            body.reset();
        }
    }

    NetResponse response;
    response.status = lastStatus;
    response.headers = std::move(lastHeaders);
    response.body = std::move(lastBody);
    return response;
}

}  // namespace thinking::runtime::net
