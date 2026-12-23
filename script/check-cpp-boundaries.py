#!/usr/bin/env python3
"""C++ 规约隔离边界守卫（AGENTS.instructions.md §2.4）。

业务/生产 C++ 代码禁止出现 try/catch/throw、裸 new/delete 与 reinterpret_cast；
唯一允许位置是隔离边界目录：
  `src/runtime/boundary/`、`src/kernel/boundary/`、`tui/boundary/`。
测试文件（tests/、*_test.cpp、selftest_*）允许用 throw 验证边界契约。

扫描前剥离 C/C++ 注释与字符串字面量（含 raw string），避免误报 JS/JSON 文本。
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SCAN_DIRS = ("src", "tui")
ALLOW_PREFIXES = (
    "src/runtime/boundary/",
    "src/kernel/boundary/",
    "tui/boundary/",
)
EXCLUDE_PARTS = {".git", "build", "node_modules", "third_party", "vcpkg_installed"}

_RAW_PREFIX_RE = re.compile(r'(?:u8|u|U|L)?R"([^()\\\s]{0,16})\(')
_KEYWORD_RE = re.compile(r"\b(try|catch|throw)\b")
_DIRECT_FFI_RE = re.compile(
    r"\bJS_(?:Get|Set)(?:Runtime|Context)?Opaque\b|\breinterpret_cast\b|\b(?:new|delete)\b"
)


def _skip_string(text: str, i: int, quote: str) -> tuple[str, int]:
    """把从 i 开始的普通字符串/字符字面量替换为空格（保留换行）。"""
    n = len(text)
    out = [" "]
    i += 1
    while i < n:
        ch = text[i]
        if ch == "\\" and i + 1 < n:
            nxt = text[i + 1]
            out.append(" " if nxt != "\n" else "\n")
            out.append(" " if nxt != "\n" else "")
            i += 2
            continue
        if ch == quote:
            out.append(" ")
            i += 1
            return "".join(out), i
        if ch == "\n":
            out.append("\n")
            i += 1
            return "".join(out), i
        out.append("\n" if ch == "\n" else " ")
        i += 1
    return "".join(out), i


def strip_cpp(text: str) -> str:
    """剥离注释与字面量，保留换行以便行号对齐。"""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
            continue
        if ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
            continue
        raw = _RAW_PREFIX_RE.match(text, i)
        if raw:
            delim = raw.group(1)
            close = ")" + delim + '"'
            end = text.find(close, raw.end())
            if end == -1:
                end = n - len(close)
            span = text[i:end + len(close)]
            out.append("".join("\n" if c == "\n" else " " for c in span))
            i = end + len(close)
            continue
        if ch in ('"', "'"):
            piece, i = _skip_string(text, i, ch)
            out.append(piece)
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def is_test_file(rel: str) -> bool:
    path = pathlib.PurePosixPath(rel)
    name = path.name
    return (
        "/tests/" in f"/{rel}"
        or name.endswith("_test.cpp")
        or name.startswith("selftest_")
    )


def scan_file(path: pathlib.Path) -> list[tuple[int, str]]:
    rel = path.relative_to(ROOT).as_posix()
    if is_test_file(rel) or rel.startswith(ALLOW_PREFIXES):
        return []
    text = path.read_text(encoding="utf-8", errors="ignore")
    stripped = strip_cpp(text)
    hits: list[tuple[int, str]] = []
    for m in _KEYWORD_RE.finditer(stripped):
        line = stripped.count("\n", 0, m.start()) + 1
        hits.append((line, m.group(1)))
    for m in _DIRECT_FFI_RE.finditer(stripped):
        if m.group(0) == "delete":
            before = stripped[:m.start()].rstrip()
            if before.endswith("=") or before.endswith("operator"):
                continue
        line = stripped.count("\n", 0, m.start()) + 1
        hits.append((line, m.group(0)))
    return hits


def main() -> int:
    violations: list[str] = []
    for scan_dir in SCAN_DIRS:
        base = ROOT / scan_dir
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix not in {".cpp", ".cc", ".cxx", ".h", ".hpp", ".mm"}:
                continue
            rel = path.relative_to(ROOT)
            if any(part in EXCLUDE_PARTS or part.startswith("build-") for part in rel.parts):
                continue
            for line, keyword in scan_file(path):
                violations.append(f"{rel.as_posix()}:{line}: forbidden C++ keyword '{keyword}'")
    if violations:
        print(
            "C++ 边界守卫失败：业务代码禁止 try/catch/throw、直接 JS_*Opaque 访问、"
            "裸 new/delete 与 reinterpret_cast（BND-*/测试除外）",
            file=sys.stderr,
        )
        for v in violations:
            print(f"  {v}", file=sys.stderr)
        return 1
    print("C++ 边界守卫通过：系统异常、QuickJS opaque、裸 new/delete 与 reinterpret_cast 均收口于隔离边界")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
