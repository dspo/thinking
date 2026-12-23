#pragma once

#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "kernel/common/error.h"
#include "kernel/common/json.h"

namespace thinking::runtime::mcp {

class McpManager {
public:
    McpManager();
    ~McpManager();
    McpManager(const McpManager &) = delete;
    McpManager &operator=(const McpManager &) = delete;
    McpManager(McpManager &&) = delete;
    McpManager &operator=(McpManager &&) = delete;

    void ensureDiscovered(const std::string &sessionId, const std::string &cwd);
    [[nodiscard]] std::vector<std::string> dynamicSources(const std::string &sessionId) const;
    [[nodiscard]] kernel::Json dynamicRegistrySnapshot(const std::string &sessionId) const;
    [[nodiscard]] std::expected<kernel::Json, kernel::Error> call(const std::string &sessionId,
                                                                  const kernel::Json &args);
    void closeAll();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace thinking::runtime::mcp
