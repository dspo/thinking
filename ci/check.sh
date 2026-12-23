#!/bin/sh
# 本地全门禁（对应 .github/workflows/ci.yml；可选 SAN=asan|ubsan|tsan 追加 sanitizer 跑测）。
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
BUILD=${BUILD:-build}
TOOLCHAIN=${CMAKE_TOOLCHAIN_FILE:?set CMAKE_TOOLCHAIN_FILE to vcpkg.cmake}

cmake -S . -B "$BUILD" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Debug
cmake --build "$BUILD" -j 8
(cd "$BUILD" && ctest --output-on-failure)
bun install
bun test
bun run typecheck
python3 script/check-cpp-boundaries.py
python3 script/check-docs-links.py
script/lint-cpp.sh "$@"

if [ -n "${SAN:-}" ]; then
    cmake -S . -B "build-$SAN" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Debug \
        -DTHINKING_SANITIZERS="$SAN"
    cmake --build "build-$SAN" -j 8
    (cd "build-$SAN" && ctest --output-on-failure)
fi
