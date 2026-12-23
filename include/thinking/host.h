#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking {

struct HostOptions {
    std::string sessionsRoot;
    std::string extensionsDir;
    std::string builtinsBundlePath;
    std::function<std::int64_t()> clock;
    int maxParallel = 8;
    int runtimeThreads = 1;
    std::vector<std::string> grantedFiles;
    std::map<std::string, std::string> grantedStores;
    std::string platform;
    std::string shell;
};

struct CommandEnvelope {
    std::uint32_t id = 0;
    std::string cmd;
    kernel::Json args = kernel::Json::object();
};

class Host {
public:
    ~Host();
    Host(const Host &) = delete;
    Host &operator=(const Host &) = delete;
    Host(Host &&) = delete;
    Host &operator=(Host &&) = delete;

    explicit Host(HostOptions options);

    [[nodiscard]] static std::expected<std::unique_ptr<Host>, kernel::Error> create(
        HostOptions options);

    [[nodiscard]] std::expected<kernel::Json, kernel::Error> submit(const CommandEnvelope &command);
    [[nodiscard]] std::expected<std::vector<kernel::Json>, kernel::Error> poll(int maxEvents,
                                                                               int waitMs = 0);
    [[nodiscard]] std::expected<kernel::Json, kernel::Error> wakeState(std::string_view sessionId);
    [[nodiscard]] std::expected<void, kernel::Error> shutdown();
    [[nodiscard]] const HostOptions &options() const { return m_options; }
    [[nodiscard]] std::int64_t nowMs() const;
    void pushEvent(kernel::Json event);

private:
    struct Impl;
    HostOptions m_options;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace thinking
