#include "runtime/effect/net_provider.h"

#include <string>
#include <vector>

namespace thinking::runtime {

NetProvider::NetProvider(NetProviderOptions options)
    : m_options(std::move(options)), m_client(m_options.onData) {}

std::expected<kernel::Json, kernel::Error> NetProvider::perform(const std::string &kind,
                                                                const kernel::Json &args,
                                                                const EffectContext &ctx) const {
    if (kind != "net.fetch") {
        return std::unexpected(kernel::Error{"unsupported_effect", "unknown net kind " + kind});
    }
    const kernel::Json *url = args.find("url");
    if (!url || !url->isString() || url->asString().empty()) {
        return std::unexpected(kernel::Error{"net_error", "url required"});
    }
    net::NetRequest request;
    request.url = url->asString();
    request.timeoutMs = m_options.timeoutMs;
    request.maxResponseBytes = m_options.maxResponseBytes;
    request.followRedirects = m_options.followRedirects;
    if (const kernel::Json *method = args.find("method"); method && method->isString()) {
        request.method = method->asString();
    } else if (const kernel::Json *body = args.find("body"); body && body->isString()) {
        request.method = "POST";
    } else {
        request.method = "GET";
    }
    if (const kernel::Json *headers = args.find("headers"); headers && headers->isArray()) {
        for (const auto &item : headers->asArray()) {
            if (item.isString()) request.headers.push_back(item.asString());
        }
    }
    if (const kernel::Json *body = args.find("body"); body && body->isString()) {
        request.body = body->asString();
    }
    if (const kernel::Json *timeout = args.find("timeoutMs");
        timeout && timeout->isInt() && timeout->asInt() > 0) {
        request.timeoutMs = timeout->asInt();
    }
    if (const kernel::Json *follow = args.find("followRedirects"); follow && follow->isBool()) {
        request.followRedirects = follow->asBool();
    }

    std::scoped_lock lock(m_mutex);
    auto response = m_client.perform(request, ctx.cancelled);
    if (!response) return std::unexpected(response.error());
    kernel::Json::Object headers;
    for (const auto &[key, value] : response->headers) {
        headers.emplace(key, kernel::Json(value));
    }
    return kernel::objectOf({{"status", kernel::Json(response->status)},
                             {"headers", kernel::Json(std::move(headers))},
                             {"body", kernel::Json(response->body)}});
}

}  // namespace thinking::runtime
