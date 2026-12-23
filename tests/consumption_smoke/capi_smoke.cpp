#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "thinking/c_api.h"

int main() {
    const auto root =
        std::filesystem::temp_directory_path() / "thinking-consumption-capi";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const std::string options =
        "{\"sessionsRoot\":\"" + root.string() + "\",\"clock\":1700000000000}";
    char *error = nullptr;
    thinking_host *host = nullptr;
    if (thinking_host_new(options.c_str(), &host, &error) != 0 || host == nullptr) {
        std::printf("thinking_host_new failed: %s\n", error != nullptr ? error : "unknown");
        if (error != nullptr) thinking_free(error);
        return 1;
    }
    char *out = nullptr;
    char *err = nullptr;
    const int rc = thinking_host_submit(host, "{\"id\":1,\"cmd\":\"listSessions\"}", &out, &err);
    if (rc != 0 || out == nullptr) {
        std::printf("submit failed: %s\n", err != nullptr ? err : "unknown");
        if (err != nullptr) thinking_free(err);
        thinking_host_free(host);
        return 2;
    }
    std::printf("capi %s response=%s\n", thinking_version(), out);
    thinking_free(out);
    if (err != nullptr) thinking_free(err);
    thinking_host_free(host);
    std::filesystem::remove_all(root);
    return 0;
}
