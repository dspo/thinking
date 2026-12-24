#include <cstdlib>
#include <iostream>
#include <rtxui/rtxui.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"

namespace {

struct Options {
    std::string sessions_root;
    std::string cwd;
    std::string model;
    std::string provider;
    std::string demo;
    bool show_help = false;
};

const char *const kUsage =
    "thinking_tui (RTXUI prototype)\n"
    "\n"
    "Usage: thinking_tui [options]\n"
    "  --sessions-root DIR   会话根目录（原型阶段仅解析，接线后启用）\n"
    "  --cwd DIR             工作目录\n"
    "  --model MODEL         模型\n"
    "  --provider PROVIDER   provider\n"
    "  --demo STATE          启动演示状态：chat|approval|model|sessions|login|login-code|\n"
    "                        inspect|help|subagent|uncertain|empty|streaming|palette|queue\n"
    "  --help                显示本帮助\n"
    "\n"
    "Headless 检查：RTXUI_HEADLESS=110x34 RTXUI_STRICT=1 thinking_tui --demo chat < /dev/null\n";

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
        } else if (arg == "--demo") {
            if (!needValue(options.demo, arg)) return false;
        } else {
            std::cerr << "unknown option: " << arg << "\n";
            return false;
        }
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
    if (!options.demo.empty()) app->applyDemoState(options.demo);
    if (!options.cwd.empty()) app->session_cwd = options.cwd;
    if (!options.model.empty()) app->session_model = options.model;
    if (!options.provider.empty()) app->session_provider = options.provider;

    rtxui::Screen screen(app);
    screen.SetInline(false);
    screen.SetBackgroundColor(rtxui::Color::RGB(15, 17, 23));
    app->on_quit = [&screen] { screen.Exit(); };
    screen.Loop();
    return 0;
}
