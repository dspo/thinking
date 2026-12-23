#pragma once

#include <quickjs.h>

namespace thinking::runtime::js {

JSModuleDef *loadRuntimeModule(JSContext *ctx);
JSModuleDef *loadNetModule(JSContext *ctx);
JSModuleDef *loadCryptoModule(JSContext *ctx);
JSModuleDef *loadGrantedModule(JSContext *ctx);
JSModuleDef *loadFsModule(JSContext *ctx);
JSModuleDef *loadEngineModule(JSContext *ctx, const char *moduleName);

}  // namespace thinking::runtime::js
