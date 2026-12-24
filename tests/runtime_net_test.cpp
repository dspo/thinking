#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kernel/common/json.h"
#include "runtime/effect/net_provider.h"
#include "runtime/net/curl_multi_loop.h"
#include "support/timeout.h"

using thinking::kernel::Json;
using thinking::kernel::objectOf;
using thinking::runtime::EffectContext;
using thinking::runtime::NetProvider;
using thinking::runtime::NetProviderOptions;

static int g_fail = 0;
static void check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++g_fail;
}

static std::string lower(std::string s) {
    for (char &c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

class TestServer {
public:
    TestServer() : listenFd(::socket(AF_INET, SOCK_STREAM, 0)) {
        int one = 1;
        check(listenFd >= 0, "net.server.socket");
        check(::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0,
              "net.server.setsockopt");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        check(::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
              "net.server.bind");
        check(::listen(listenFd, 16) == 0, "net.server.listen");
        socklen_t len = sizeof(addr);
        check(::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len) == 0,
              "net.server.getsockname");
        port = ntohs(addr.sin_port);
        thread = std::thread([this] { acceptLoop(); });
    }
    ~TestServer() {
        stop.store(true);
        if (listenFd >= 0) ::close(listenFd);
        if (thread.joinable()) thread.join();
        std::vector<std::thread> toJoin;
        {
            std::scoped_lock lock(clientsMutex);
            toJoin.swap(clients);
        }
        for (auto &client : toJoin) {
            if (client.joinable()) client.join();
        }
    }
    std::string url(const std::string &path) const {
        return "http://127.0.0.1:" + std::to_string(port) + path;
    }
    int connectionCount() const { return connections.load(); }

private:
    static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
    void acceptLoop() {
        while (!stop.load()) {
            pollfd pfd{listenFd, POLLIN, 0};
            const int ready = ::poll(&pfd, 1, 20);
            if (ready <= 0) continue;
            const int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) continue;
            connections.fetch_add(1);
            std::scoped_lock lock(clientsMutex);
            clients.emplace_back([this, fd] {
                handleConnection(fd);
                ::close(fd);
            });
        }
    }
    void handleConnection(int fd) {
        std::string buffer;
        while (!stop.load()) {
            if (stop.load()) break;
            pollfd pfd{fd, POLLIN, 0};
            const int ready = ::poll(&pfd, 1, 50);
            if (ready <= 0) continue;
            char chunk[4096];
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buffer.append(chunk, static_cast<std::size_t>(n));
            const std::size_t headerEnd = buffer.find("\r\n\r\n");
            if (headerEnd == std::string::npos) continue;
            std::string head = buffer.substr(0, headerEnd);
            std::string body = buffer.substr(headerEnd + 4);
            const std::size_t firstLineEnd = head.find("\r\n");
            const std::string requestLine = head.substr(0, firstLineEnd);
            std::map<std::string, std::string> headers;
            if (firstLineEnd != std::string::npos) {
                std::size_t pos = firstLineEnd + 2;
                while (pos < head.size()) {
                    std::size_t next = head.find("\r\n", pos);
                    if (next == std::string::npos) next = head.size();
                    std::string line = head.substr(pos, next - pos);
                    const std::size_t colon = line.find(':');
                    if (colon != std::string::npos) {
                        headers[lower(line.substr(0, colon))] = line.substr(colon + 1);
                    }
                    pos = next + 2;
                }
            }
            std::size_t contentLength = 0;
            if (headers.contains("content-length")) {
                contentLength = static_cast<std::size_t>(std::stoul(headers["content-length"]));
            }
            if (body.size() < contentLength) continue;
            buffer = body.substr(contentLength);
            std::string method = "GET";
            std::string path = "/";
            const std::size_t sp1 = requestLine.find(' ');
            const std::size_t sp2 =
                sp1 == std::string::npos ? std::string::npos : requestLine.find(' ', sp1 + 1);
            if (sp1 != std::string::npos && sp2 != std::string::npos) {
                method = requestLine.substr(0, sp1);
                path = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);
            }
            auto response = route(method, path, body.substr(0, contentLength), headers);
            std::size_t sent = 0;
            while (sent < response.size()) {
                const ssize_t nwrite =
                    ::send(fd, response.data() + sent, response.size() - sent, 0);
                if (nwrite <= 0) break;
                sent += static_cast<std::size_t>(nwrite);
            }
        }
    }
    std::string route(const std::string &method, const std::string &path, const std::string &body,
                      const std::map<std::string, std::string> &headers) {
        auto make = [](int status, const std::string &reason, const std::string &extra,
                       const std::string &responseBody) {
            return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n" + extra +
                   "Content-Length: " + std::to_string(responseBody.size()) +
                   "\r\nConnection: keep-alive\r\n\r\n" + responseBody;
        };
        if (path == "/echo" || path == "/") {
            const std::string x = headers.contains("x-test") ? headers.at("x-test") : "";
            const std::string responseBody = method + "|" + body + "|" + x;
            if (method == "HEAD") {
                return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(responseBody.size()) +
                       "\r\nConnection: keep-alive\r\n\r\n";
            }
            return make(200, "OK", "Content-Type: text/plain\r\nX-Response: yes\r\n", responseBody);
        }
        if (path == "/status404") return make(404, "Not Found", "", "missing");
        if (path == "/redirect") return make(302, "Found", "Location: /echo\r\n", "redirect");
        if (path.starts_with("/chain/")) {
            const int n = std::stoi(path.substr(7));
            if (n <= 0) return make(200, "OK", "", "chain-done");
            return make(302, "Found", "Location: /chain/" + std::to_string(n - 1) + "\r\n",
                        "chain");
        }
        if (path == "/slow") {
            const auto deadline =
                std::chrono::steady_clock::now() + thinking::test::scaledTimeout(400);
            while (!stop.load() && std::chrono::steady_clock::now() < deadline) sleepMs(10);
            return make(200, "OK", "", "slow-done");
        }
        if (path == "/large") return make(200, "OK", "", std::string(4096, 'x'));
        return make(404, "Not Found", "", "unknown");
    }

    int listenFd = -1;
    int port = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> connections{0};
    std::thread thread;
    std::mutex clientsMutex;
    std::vector<std::thread> clients;
};

int main() {
    TestServer server;
    NetProviderOptions options;
    check(options.maxResponseBytes == (16U << 20U), "net.default_16mib_cap");
    check(thinking::runtime::net::isHttpsToHttpDowngrade("https://a/x", "http://a/y"),
          "net.redirect_downgrade_helper_true");
    check(!thinking::runtime::net::isHttpsToHttpDowngrade("http://a/x", "https://a/y"),
          "net.redirect_downgrade_helper_upgrade_ok");

    NetProvider provider;
    EffectContext ctx;
    auto get =
        provider.perform("net.fetch",
                         objectOf({{"url", Json(server.url("/echo"))},
                                   {"headers", thinking::kernel::arrayOf({Json("X-Test:abc")})}}),
                         ctx);
    check(get.has_value() && get->find("status")->asInt() == 200 &&
              get->find("body")->asString() == "GET||abc" &&
              get->find("headers")->find("x-response") &&
              get->find("headers")->find("x-response")->asString() == "yes" &&
              !get->find("headers")->find("X-Response"),
          "net.get_headers_status_lowercase");
    auto post = provider.perform("net.fetch",
                                 objectOf({{"url", Json(server.url("/echo"))},
                                           {"method", Json("POST")},
                                           {"body", Json("payload")}}),
                                 ctx);
    check(post.has_value() && post->find("body")->asString() == "POST|payload|", "net.post_body");
    auto head = provider.perform(
        "net.fetch", objectOf({{"url", Json(server.url("/echo"))}, {"method", Json("HEAD")}}), ctx);
    check(head.has_value() && head->find("status")->asInt() == 200 &&
              head->find("body")->asString().empty(),
          "net.head_empty_body");
    auto notFound =
        provider.perform("net.fetch", objectOf({{"url", Json(server.url("/status404"))}}), ctx);
    check(notFound.has_value() && notFound->find("status")->asInt() == 404 &&
              notFound->find("body")->asString() == "missing",
          "net.http_status_not_an_error");

    auto redirect =
        provider.perform("net.fetch", objectOf({{"url", Json(server.url("/redirect"))}}), ctx);
    check(redirect.has_value() && redirect->find("status")->asInt() == 200 &&
              redirect->find("body")->asString() == "GET||",
          "net.redirect_followed");
    auto disabled = provider.perform(
        "net.fetch",
        objectOf({{"url", Json(server.url("/redirect"))}, {"followRedirects", Json(false)}}), ctx);
    check(disabled.has_value() && disabled->find("status")->asInt() == 302,
          "net.redirect_disabled_returns_302");
    auto chainOk =
        provider.perform("net.fetch", objectOf({{"url", Json(server.url("/chain/5"))}}), ctx);
    check(chainOk.has_value() && chainOk->find("status")->asInt() == 200 &&
              chainOk->find("body")->asString() == "chain-done",
          "net.redirect_five_allowed");
    auto chainTooMany =
        provider.perform("net.fetch", objectOf({{"url", Json(server.url("/chain/6"))}}), ctx);
    check(!chainTooMany.has_value() && chainTooMany.error().code == "too_many_redirects",
          "net.redirect_limit_rejected");

    auto timed = provider.perform(
        "net.fetch", objectOf({{"url", Json(server.url("/slow"))}, {"timeoutMs", Json(80)}}), ctx);
    check(!timed.has_value() && timed.error().code == "timeout", "net.timeout_error");

    std::atomic<bool> cancelNow{false};
    std::thread canceller([&cancelNow] {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        cancelNow.store(true);
    });
    EffectContext cancelCtx = ctx;
    cancelCtx.cancelled = [&cancelNow] { return cancelNow.load(); };
    auto aborted = provider.perform(
        "net.fetch", objectOf({{"url", Json(server.url("/slow"))}, {"timeoutMs", Json(5000)}}),
        cancelCtx);
    canceller.join();
    check(!aborted.has_value() && aborted.error().code == "aborted", "net.cancel_aborted");

    NetProviderOptions smallOptions;
    smallOptions.maxResponseBytes = 1024;
    NetProvider smallProvider(smallOptions);
    auto tooLarge =
        smallProvider.perform("net.fetch", objectOf({{"url", Json(server.url("/large"))}}), ctx);
    check(!tooLarge.has_value() && tooLarge.error().code == "response_too_large",
          "net.response_cap_enforced");

    std::string streamed;
    NetProviderOptions streamOptions;
    streamOptions.onData = [&streamed](std::string_view chunk) { streamed.append(chunk); };
    NetProvider streamProvider(streamOptions);
    auto streamedRes =
        streamProvider.perform("net.fetch", objectOf({{"url", Json(server.url("/echo"))}}), ctx);
    check(streamedRes.has_value() && streamed == streamedRes->find("body")->asString(),
          "net.stream_chunks_callback");

    // Connection reuse: sequential requests share one keep-alive connection.
    const int connectionsBefore = server.connectionCount();
    for (int i = 0; i < 3; ++i) {
        auto again =
            provider.perform("net.fetch", objectOf({{"url", Json(server.url("/echo"))}}), ctx);
        check(again.has_value(), "net.reuse_request_ok");
    }
    check(server.connectionCount() - connectionsBefore <= 1, "net.connection_reuse_sequential");

    std::vector<std::thread> threads;
    threads.reserve(4);
    std::atomic<int> concurrentOk{0};
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&provider, &ctx, &server, &concurrentOk] {
            auto result =
                provider.perform("net.fetch", objectOf({{"url", Json(server.url("/echo"))}}), ctx);
            if (result.has_value() && result->find("status")->asInt() == 200)
                concurrentOk.fetch_add(1);
        });
    }
    for (auto &thread : threads) thread.join();
    check(concurrentOk.load() == 4, "net.concurrent_requests_ok");
    check(server.connectionCount() - connectionsBefore <= 2, "net.connection_reuse_concurrent");

    check(!provider
               .perform(
                   "net.fetch",
                   objectOf({{"url", Json("http://127.0.0.1:1/nope")}, {"timeoutMs", Json(200)}}),
                   ctx)
               .has_value(),
          "net.connection_error");
    check(!provider.perform("net.other", Json::object(), ctx).has_value(), "net.unknown_kind");
    return g_fail == 0 ? 0 : 1;
}
