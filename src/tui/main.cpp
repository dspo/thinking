#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <rtxui/rtxui.hpp>
#include <string>
#include <string_view>

#include "app.h"

namespace {

struct Options {
    std::string sessions_root;
    std::string cwd;
    std::string model;
    std::string provider;
    std::string extensions_dir;
    std::string builtins_manifest;
    std::string demo;
    std::string session_id;
    bool new_session = false;
    bool show_help = false;
};

const char *const kUsage =
    "thinking_tui (C++23 + RTXUI)\n"
    "\n"
    "Usage: thinking_tui [options]\n"
    "  --sessions-root DIR      会话根目录（默认 $THINKING_SESSIONS_ROOT 或 "
    "~/.local/share/thinking/sessions）\n"
    "  --cwd DIR                工作目录（默认当前目录）\n"
    "  --model MODEL            模型路由键（如 opencode-go/glm-5.2）\n"
    "  --provider PROVIDER      provider\n"
    "  --extensions-dir DIR     额外扩展目录（调试/测试）\n"
    "  --builtins-manifest PATH 内建扩展 manifest（默认随构建路径）\n"
    "  --session ID             打开指定会话（默认恢复最近活跃会话）\n"
    "  --new                    启动时新建会话（默认恢复最近活跃会话）\n"
    "  --demo STATE             原型演示（mock 数据，不连接 "
    "Host）：chat|approval|model|sessions|login|\n"
    "                           "
    "login-code|inspect|help|subagent|uncertain|empty|streaming|palette|queue\n"
    "  --help                   显示本帮助\n"
    "\n"
    "正式模式（默认）连接同进程 thinking_runtime Host，并在 sessions-root 上持有单实例锁。\n"
    "Headless 检查：RTXUI_HEADLESS=110x34 RTXUI_STRICT=1 thinking_tui --demo chat < /dev/null\n";

std::string defaultSessionsRoot() {
    if (const char *env = std::getenv("THINKING_SESSIONS_ROOT"); env != nullptr && *env != '\0') {
        return env;
    }
    const char *home = std::getenv("HOME");
    return (std::filesystem::path(home == nullptr ? "." : home) / ".local" / "share" / "thinking" /
            "sessions")
        .string();
}

bool parseArgs(int argc, char **argv, Options &options) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            options.show_help = true;
            continue;
        }
        auto needValue = [&](std::string &target, std::string_view name) -> bool {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << name << "\n";
                return false;
            }
            target = argv[++i];
            return true;
        };
        if (arg == "--sessions-root") {
            if (!needValue(options.sessions_root, arg)) return false;
        } else if (arg == "--cwd") {
            if (!needValue(options.cwd, arg)) return false;
        } else if (arg == "--model") {
            if (!needValue(options.model, arg)) return false;
        } else if (arg == "--provider") {
            if (!needValue(options.provider, arg)) return false;
        } else if (arg == "--extensions-dir") {
            if (!needValue(options.extensions_dir, arg)) return false;
        } else if (arg == "--builtins-manifest") {
            if (!needValue(options.builtins_manifest, arg)) return false;
        } else if (arg == "--session") {
            if (!needValue(options.session_id, arg)) return false;
        } else if (arg == "--new") {
            options.new_session = true;
        } else if (arg == "--demo") {
            if (!needValue(options.demo, arg)) return false;
        } else {
            std::cerr << "unknown option: " << arg << "\n";
            return false;
        }
    }
    if (!options.session_id.empty() && options.new_session) {
        std::cerr << "--session and --new are mutually exclusive\n";
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    Options options;
    if (!parseArgs(argc, argv, options)) {
        std::cerr << kUsage;
        return 2;
    }
    if (options.show_help) {
        std::cout << kUsage;
        return 0;
    }

    auto app = rtxui::Ref<thinking::tui::TuiApp>::New();
    const bool demo = !options.demo.empty();
    if (demo) {
        app->applyDemoState(options.demo);
        if (!options.cwd.empty()) app->session_cwd = options.cwd;
        if (!options.model.empty()) app->session_model = options.model;
        if (!options.provider.empty()) app->session_provider = options.provider;
    } else {
        thinking::tui::TuiLaunchOptions launch;
        launch.sessions_root =
            options.sessions_root.empty() ? defaultSessionsRoot() : options.sessions_root;
        if (options.cwd.empty()) {
            std::error_code ec;
            const auto cwd = std::filesystem::current_path(ec);
            launch.cwd = ec ? std::string(".") : cwd.string();
        } else {
            launch.cwd = options.cwd;
        }
        launch.model = options.model;
        launch.provider = options.provider;
        launch.extensions_dir = options.extensions_dir;
        launch.builtins_bundle_path = options.builtins_manifest;
        launch.session_id = options.session_id;
        launch.new_session = options.new_session;
        std::string error;
        if (!app->start(launch, &error)) {
            std::cerr << "thinking_tui: " << error << "\n";
            return 2;
        }
    }

    {
        rtxui::Screen screen(app);
        screen.SetInline(false);
        screen.SetBackgroundColor(rtxui::Color::RGB(15, 17, 23));
        app->on_quit = [&screen] { screen.Exit(); };
        screen.Loop();
        app->on_quit = nullptr;
    }
    app->shutdown();
    return 0;
}
