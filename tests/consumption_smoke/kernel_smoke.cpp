#include <cstdio>

#include "thinking/export.h"
#include "thinking/version.h"

int main() {
    thinking::kernel::SessionState state{};
    auto exported =
        thinking::exportTranscript(state, "kernel-smoke", thinking::ExportFormat::Jsonl);
    if (!exported) {
        std::printf("exportTranscript failed: %s: %s\n", exported.error().code.c_str(),
                    exported.error().message.c_str());
        return 1;
    }
    std::printf("kernel %s export bytes=%zu\n", THINKING_VERSION, exported->size());
    return 0;
}
