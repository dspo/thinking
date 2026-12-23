#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

#include "thinking/host.h"
#include "thinking/version.h"

int main() {
    const auto root =
        std::filesystem::temp_directory_path() / "thinking-consumption-smoke";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    thinking::HostOptions options;
    options.sessionsRoot = root.string();
    options.clock = [] { return 1700000000000LL; };
#ifdef THINKING_SMOKE_BUILTINS
    if (std::filesystem::exists(THINKING_SMOKE_BUILTINS)) {
        options.builtinsBundlePath = THINKING_SMOKE_BUILTINS;
    }
#else
    (void)0;
#endif
    auto host = thinking::Host::create(std::move(options));
    if (!host) {
        std::printf("host create failed: %s: %s\n", host.error().code.c_str(),
                    host.error().message.c_str());
        return 1;
    }
    thinking::CommandEnvelope envelope;
    envelope.id = 1;
    envelope.cmd = "listSessions";
    envelope.args = thinking::kernel::Json::object();
    auto listed = (*host)->submit(envelope);
    if (!listed) {
        std::printf("listSessions failed: %s\n", listed.error().code.c_str());
        return 2;
    }
    const auto *sessions = listed->find("sessions");
    const std::size_t count =
        sessions != nullptr && sessions->isArray() ? sessions->asArray().size() : 0;
    std::printf("thinking %s list sessions=%zu\n", THINKING_VERSION, count);
    (void)(*host)->shutdown();
    std::filesystem::remove_all(root);
    return count == 0 ? 0 : 3;
}
