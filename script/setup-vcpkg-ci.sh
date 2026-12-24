#!/bin/sh
# CI vcpkg 准备：浅克隆最新 vcpkg 后补齐 vcpkg.json builtin-baseline 指向的历史提交。
# 仅 --depth 1 克隆会导致 manifest 模式报 "failed to git show <baseline>:versions/baseline.json"。
set -eu

VCPKG_ROOT=${VCPKG_ROOT:?set VCPKG_ROOT}
if [ ! -d "$VCPKG_ROOT/.git" ]; then
    git clone --depth 1 https://github.com/microsoft/vcpkg.git "$VCPKG_ROOT"
fi

baseline="$(sed -n 's/.*"builtin-baseline"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' vcpkg.json | head -n 1)"
if [ -n "$baseline" ] && ! git -C "$VCPKG_ROOT" cat-file -e "${baseline}^{commit}" 2>/dev/null; then
    git -C "$VCPKG_ROOT" fetch --depth 1 origin "$baseline"
fi

if [ ! -f "$VCPKG_ROOT/vcpkg" ] && [ ! -f "$VCPKG_ROOT/vcpkg.exe" ]; then
    sh "$VCPKG_ROOT/bootstrap-vcpkg.sh" -disableMetrics
fi
