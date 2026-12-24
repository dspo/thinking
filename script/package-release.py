#!/usr/bin/env python3
"""把顶层构建的安装组件打包为 GitHub Release 资产。

产物（prefix 相对路径布局，可直接解压到同一 prefix）：
  thinking-kernel-<version>-<platform>.tar.gz
  thinking-runtime-<version>-<platform>.tar.gz

thinking-extensions 是平台无关的数据制品，由 release workflow 的独立 job 从
extensions/dist 打包（见 .github/workflows/release.yml）。

用法：
  python3 script/package-release.py --build-dir build --out-dir dist \
      --version 0.1.0 --platform macos-arm64
"""
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path


def run(cmd: list[str]) -> None:
    proc = subprocess.run(cmd, text=True, capture_output=True)
    if proc.returncode != 0:
        sys.stderr.write(f"command failed ({proc.returncode}): {' '.join(cmd)}\n")
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        raise SystemExit(1)


def archive_tree(root: Path, archive: Path) -> None:
    files = sorted(p for p in root.rglob("*") if p.is_file())
    if not files:
        raise SystemExit(f"refusing to create empty archive: {root}")
    with tarfile.open(archive, "w:gz") as tar:
        for path in files:
            tar.add(path, arcname=path.relative_to(root).as_posix(), recursive=False)


def install_component(build: Path, prefix: Path, component: str) -> None:
    run(
        [
            "cmake",
            "--install",
            str(build),
            "--prefix",
            str(prefix),
            "--component",
            component,
        ]
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", required=True)
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--platform", required=True)
    args = parser.parse_args()

    build = Path(args.build_dir).resolve()
    out = Path(args.out_dir).resolve()
    out.mkdir(parents=True, exist_ok=True)

    stage_root = Path(tempfile.mkdtemp(prefix="thinking-release-", dir=out))
    try:
        for component in ("thinking-kernel", "thinking-runtime"):
            prefix = stage_root / component
            install_component(build, prefix, component)
            if not any(p.is_file() for p in prefix.rglob("*")):
                raise SystemExit(f"component {component} installed no files")
            archive = out / f"{component}-{args.version}-{args.platform}.tar.gz"
            archive_tree(prefix, archive)
            print(f"packaged {archive.name} ({archive.stat().st_size} bytes)")
    finally:
        shutil.rmtree(stage_root, ignore_errors=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
