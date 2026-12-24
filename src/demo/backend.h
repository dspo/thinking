#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "json_util.h"

namespace thinking {
class Host;
}

namespace thinking::tui {

struct TuiLaunchOptions {
    std::string sessions_root;
    std::string cwd;
    std::string model;
    std::string provider;
    std::string extensions_dir;
    std::string builtins_bundle_path;
    std::string session_id;
    bool new_session = false;
};

// Host 客户端与视图原始状态（entries/docs/tasks/live 补丁）。不依赖 RTXUI。
class TuiBackend {
public:
    TuiBackend();
    ~TuiBackend();
    TuiBackend(const TuiBackend &) = delete;
    TuiBackend &operator=(const TuiBackend &) = delete;
    TuiBackend(TuiBackend &&) = delete;
    TuiBackend &operator=(TuiBackend &&) = delete;

    [[nodiscard]] bool start(const TuiLaunchOptions &options, std::string *error);
    void shutdown();
    [[nodiscard]] bool running() const;
    [[nodiscard]] int pollTimeoutMs() const;

    std::optional<Json> submit(const std::string &command, Json args, std::string *error = nullptr);
    // 慢命令（invoke：目录/登录设备流）在专用工作线程执行，UI 线程不阻塞。
    bool submitAsync(const std::string &command, Json args);
    // 请求取消某会话在途 invoke（可按内部命令名过滤；触发 Host abort 取消信号，由控制线程提交 abort 清理）。
    bool cancelActiveInvoke(const std::string &sessionId, const std::string &commandName = {});
    std::vector<Json> pollEvents(int maxEvents = 128);

    // 打开会话视图；asSubagent 时同时打开只读子会话视图。
    bool openSession(const std::string &sessionId, bool readOnly, bool asSubagent,
                     std::string *error);
    bool openSubagentView(const std::string &sessionId, std::string *error);
    bool closeSubagentView();
    bool loadEarlier(std::string *error);
    bool createSession(const std::string &cwd, const std::string &model,
                       const std::string &provider, std::string *sessionId, std::string *error);
    bool listSessions(Json *out, std::string *error);

    // 事件归约（返回 true 表示当前会话 UI 需要刷新）。
    bool applyEvent(const Json &event);

    std::string session_id;
    std::string view_id;
    std::uint64_t cursor = 0;
    bool has_before = false;
    std::string before;
    bool read_only = false;
    std::map<std::string, Json> docs;
    std::vector<Json> entries;
    std::vector<Json> tasks;
    std::map<std::string, std::string> live_targets;
    std::string live_run_id;
    bool wake_active = false;
    bool wake_has_at = false;
    std::int64_t wake_at = 0;

    std::string subagent_session_id;
    std::string subagent_view_id;
    std::vector<Json> subagent_entries;
    bool subagent_has_before = false;
    std::string subagent_before;

    std::vector<std::string> recent_events;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace thinking::tui
