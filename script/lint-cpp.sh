#!/bin/sh
# C++ 规约门禁（AGENTS.instructions.md §1.4）：
# 对变更的 C++ 文件跑 clang-format 校验 + clang-tidy（需 build/compile_commands.json）。
# 用法：
#   script/lint-cpp.sh [--fix] [文件...]
# 无文件参数时取 diff（默认 main...HEAD 相对变更 + 工作区/未跟踪改动）；
#   LINT_CPP_BASE=<rev> 可指定比较基线（CI push 的上一提交 / 审计 main 区间）。
# 工具路径：优先环境变量 CLANG_FORMAT / CLANG_TIDY；否则自动发现 LLVM 22
#   （Homebrew llvm@22、PATH、/usr/lib/llvm-22、xcrun clang-format 兜底）。
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

FIX=0
if [ "${1-}" = "--fix" ]; then
    FIX=1
    shift
fi

TMPFILE=$(mktemp)
trap 'rm -f "$TMPFILE"' EXIT
# 可受检文件筛选：扩展名 + 排除目录。显式传参（pre-commit）与默认选取共用同一规则，
# 保证豁免在两种模式下一致（此前显式传参路径绕过豁免，会把 libs/quickmirror 按本仓
# .clang-format 误判）。
filter_lintable() {
    while IFS= read -r f; do
        [ -f "$f" ] || continue
        case "$f" in
            *.cpp|*.cc|*.cxx|*.h|*.hpp|*.mm) ;;
            *) continue ;;
        esac
        case "$f" in
            third_party/*|build/*|build-*/*|node_modules/*|*/node_modules/*|vcpkg_installed/*|build/vcpkg_installed/*) continue ;;
        esac
        printf '%s\n' "$f"
    done
}
FILES=""
if [ "$#" -gt 0 ]; then
    FILES=$(printf '%s\n' "$@" | filter_lintable)
else
    BASE=${LINT_CPP_BASE:-main}
    if ! git rev-parse --verify --quiet "$BASE^{commit}" >/dev/null 2>&1; then
        BASE=HEAD
    fi
    {
        git diff --name-only --diff-filter=ACMR "$BASE"...HEAD -- 2>/dev/null || true
        git diff --name-only --diff-filter=ACMR HEAD -- 2>/dev/null || true
        git ls-files --others --exclude-standard -- 2>/dev/null || true
    } | sort -u | filter_lintable > "$TMPFILE"
    FILES=$(cat "$TMPFILE")
fi

# 不入 clang-tidy 的例外（当前无；新增须在此登记并在 AGENTS.instructions.md §1.3 写明理由）。
is_exempt_from_clang_tidy() {
    return 1
}
CLANG_TIDY_FILES=$(printf '%s\n' $FILES | while IFS= read -r f; do
    is_exempt_from_clang_tidy "$f" || printf '%s\n' "$f"
done)

if [ -z "$FILES" ]; then
    echo "lint-cpp: 无 C++ 变更文件"
    exit 0
fi

resolve_tool() {
    name=$1
    envvar=$2
    eval "override=\${$envvar:-}"
    if [ -n "$override" ]; then
        if command -v "$override" >/dev/null 2>&1; then
            command -v "$override"
            return 0
        fi
        if [ -x "$override" ]; then
            printf '%s\n' "$override"
            return 0
        fi
    fi
    # 本仓基准工具链 LLVM 22（Homebrew keg-only / Linux llvm-22）优先于 PATH 旧版
    for d in /opt/homebrew/opt/llvm@22/bin /usr/local/opt/llvm@22/bin /usr/lib/llvm-22/bin; do
        if [ -x "$d/$name" ]; then
            printf '%s\n' "$d/$name"
            return 0
        fi
    done
    if command -v "$name" >/dev/null 2>&1; then
        command -v "$name"
        return 0
    fi
    for v in 22 21 20 19 18; do
        if command -v "$name-$v" >/dev/null 2>&1; then
            command -v "$name-$v"
            return 0
        fi
    done
    for d in /opt/homebrew/opt/llvm*/bin /usr/local/opt/llvm*/bin /usr/lib/llvm-*/bin; do
        if [ -x "$d/$name" ]; then
            printf '%s\n' "$d/$name"
            return 0
        fi
    done
    if [ "$name" = "clang-format" ] && command -v xcrun >/dev/null 2>&1; then
        p=$(xcrun --find clang-format 2>/dev/null || true)
        if [ -n "$p" ] && [ -x "$p" ]; then
            printf '%s\n' "$p"
            return 0
        fi
    fi
    return 1
}

CLANG_FORMAT=${CLANG_FORMAT:-$(resolve_tool clang-format CLANG_FORMAT || true)}
if [ -z "$CLANG_FORMAT" ] || [ ! -x "$CLANG_FORMAT" ]; then
    echo "lint-cpp: 找不到 clang-format（安装 llvm@22 或设 CLANG_FORMAT）" >&2
    exit 2
fi
CLANG_TIDY=${CLANG_TIDY:-$(resolve_tool clang-tidy CLANG_TIDY || true)}
if [ -z "$CLANG_TIDY" ] || [ ! -x "$CLANG_TIDY" ]; then
    echo "lint-cpp: 找不到 clang-tidy（安装 llvm@22 或设 CLANG_TIDY）" >&2
    exit 2
fi

RC=0
echo "lint-cpp: clang-format ($("$CLANG_FORMAT" --version 2>/dev/null | head -1))"
if [ "$FIX" -eq 1 ]; then
    # shellcheck disable=SC2086
    "$CLANG_FORMAT" -i -style=file:"$ROOT/.clang-format" $FILES
else
    for f in $FILES; do
        "$CLANG_FORMAT" --dry-run --Werror -style=file:"$ROOT/.clang-format" "$f" || RC=1
    done
fi
[ "$RC" -eq 0 ] || exit "$RC"

if [ ! -f "$ROOT/build/compile_commands.json" ]; then
    echo "lint-cpp: 缺 build/compile_commands.json，先 cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=\$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake && cmake --build build" >&2
    exit 2
fi

echo "lint-cpp: clang-tidy ($("$CLANG_TIDY" --version 2>/dev/null | head -1))"
if [ -z "$CLANG_TIDY_FILES" ]; then
    echo "lint-cpp: 变更文件均为豁免 clang-tidy 的生成表，跳过 clang-tidy"
    exit "$RC"
fi
if [ "$(uname -s)" = "Darwin" ] && SDK=$(xcrun --show-sdk-path 2>/dev/null); then
    for f in $CLANG_TIDY_FILES; do
        "$CLANG_TIDY" -p "$ROOT/build" --config-file="$ROOT/.clang-tidy" \
            --warnings-as-errors='*' \
            --extra-arg=-isysroot --extra-arg="$SDK" \
            --quiet "$f" || RC=1
    done
else
    for f in $CLANG_TIDY_FILES; do
        "$CLANG_TIDY" -p "$ROOT/build" --config-file="$ROOT/.clang-tidy" \
            --warnings-as-errors='*' \
            --quiet "$f" || RC=1
    done
fi
exit "$RC"
