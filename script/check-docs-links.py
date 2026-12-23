#!/usr/bin/env python3
"""文档链接检查：README/CHANGELOG/docs 下 Markdown 相对链接目标必须存在。"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
SKIP_SCHEMES = ("http://", "https://", "mailto:", "tel:", "#")


def check_file(path: pathlib.Path) -> list[str]:
    errors: list[str] = []
    text = path.read_text(encoding="utf-8", errors="ignore")
    in_fence = False
    for lineno, line in enumerate(text.splitlines(), 1):
        stripped = line.lstrip()
        if stripped.startswith("```") or stripped.startswith("~~~"):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        # 去除行内代码，避免把代码里的 markdown 语法当链接。
        line = re.sub(r"`[^`]*`", "", line)
        for match in LINK_RE.finditer(line):
            target = match.group(1).strip()
            if not target or target.startswith(SKIP_SCHEMES):
                continue
            target = target.split("#", 1)[0].split("?", 1)[0]
            if not target:
                continue
            resolved = (path.parent / target).resolve()
            if not resolved.exists():
                rel = path.relative_to(ROOT).as_posix()
                errors.append(f"{rel}:{lineno}: broken link '{target}'")
    return errors


def main() -> int:
    files = [ROOT / "README.md", ROOT / "CHANGELOG.md"]
    files += sorted((ROOT / "docs").rglob("*.md"))
    errors: list[str] = []
    for file in files:
        if file.is_file():
            errors.extend(check_file(file))
    if errors:
        print("docs link check failed:", file=sys.stderr)
        for error in errors:
            print(f"  {error}", file=sys.stderr)
        return 1
    print(f"docs link check passed ({sum(1 for f in files if f.is_file())} markdown files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
