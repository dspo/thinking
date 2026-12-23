#include "runtime/js/modules/modules.h"

#include <cstring>
#include <string_view>

namespace thinking::runtime::js {

JSModuleDef *loadEngineModule(JSContext *ctx, const char *moduleName) {
    if (moduleName == nullptr) return nullptr;
    const std::string_view name(moduleName);
    if (name == "engine:runtime") return loadRuntimeModule(ctx);
    if (name == "engine:net") return loadNetModule(ctx);
    if (name == "engine:crypto") return loadCryptoModule(ctx);
    if (name == "engine:granted") return loadGrantedModule(ctx);
    if (name == "engine:fs") return loadFsModule(ctx);
    JS_ThrowReferenceError(ctx, "module not allowed: %s", moduleName);
    return nullptr;
}

}  // namespace thinking::runtime::js
