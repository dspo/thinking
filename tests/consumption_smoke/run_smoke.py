#!/usr/bin/env python3
"""安装态消费冒烟：cmake --install -> 独立工程 find_package(thinking CONFIG) -> 构建并运行 list。"""
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def cache_value(cache_text: str, key: str) -> str | None:
    match = re.search(rf"^{re.escape(key)}:.*?=(.*)$", cache_text, re.MULTILINE)
    return match.group(1).strip() if match else None


def run(cmd: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
    if proc.returncode != 0:
        sys.stderr.write(f"command failed ({proc.returncode}): {' '.join(cmd)}\n")
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        raise SystemExit(1)
    return proc


def main() -> int:
    if len(sys.argv) < 4:
        sys.stderr.write("usage: run_smoke.py <build-dir> <smoke-source> <work-dir>\n")
        return 2
    build = Path(sys.argv[1]).resolve()
    smoke_src = Path(sys.argv[2]).resolve()
    work = Path(sys.argv[3]).resolve()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)
    cache_text = (build / "CMakeCache.txt").read_text()
    generator = cache_value(cache_text, "CMAKE_GENERATOR") or "Ninja"
    toolchain = cache_value(cache_text, "CMAKE_TOOLCHAIN_FILE")
    xxhash_dir = cache_value(cache_text, "xxHash_DIR")
    qjs_source = cache_value(cache_text, "quickjs_SOURCE_DIR") or cache_value(
        cache_text, "quickjs_ng_SOURCE_DIR"
    )
    if not qjs_source:
        candidate = build / "_deps" / "quickjs_ng-src"
        if candidate.is_dir():
            qjs_source = str(candidate)
    vcpkg_installed = cache_value(cache_text, "VCPKG_INSTALLED_DIR")
    vcpkg_triplet = cache_value(cache_text, "VCPKG_TARGET_TRIPLET")
    curl_dir = cache_value(cache_text, "CURL_DIR")
    qjs_library = None
    for candidate in sorted(build.rglob("libqjs.a")):
        if "consumption_smoke_work" not in candidate.parts:
            qjs_library = candidate
            break
    if not qjs_source or qjs_library is None:
        sys.stderr.write("run_smoke: cannot locate host QuickJS-ng headers/library from build tree\n")
        return 1

    prefix = work / "install"
    run(["cmake", "--install", str(build), "--prefix", str(prefix)])

    # 安装产物清单冒烟：kernel / runtime 两个 CMake 包 + 独立 extensions 资源。
    required = [
        "include/thinking/host.h",
        "include/thinking/session.h",
        "include/thinking/export.h",
        "include/thinking/c_api.h",
        "include/thinking/version.h",
        "include/kernel/common/json.h",
        "lib/cmake/thinking-kernel/thinking-kernelConfig.cmake",
        "lib/cmake/thinking-kernel/thinking-kernelConfigVersion.cmake",
        "lib/cmake/thinking-kernel/thinkingKernelTargets.cmake",
        "lib/cmake/thinking-runtime/thinking-runtimeConfig.cmake",
        "lib/cmake/thinking-runtime/thinking-runtimeConfigVersion.cmake",
        "lib/cmake/thinking-runtime/thinkingRuntimeTargets.cmake",
        "share/thinking/extensions/manifest.json",
    ]
    for rel in required:
        if not (prefix / rel).is_file():
            sys.stderr.write(f"missing installed artifact: {rel}\n")
            return 1
    if not any((prefix / "bin").glob("thinking_cli*")):
        sys.stderr.write("missing installed thinking_cli\n")
        return 1
    if not any((prefix / "lib").glob("libthinking_c*")) and not any(
        (prefix / "bin").glob("thinking_c*")
    ):
        sys.stderr.write("missing installed C ABI shared library\n")
        return 1
    if not any((prefix / "share/thinking/extensions").glob("*.js")):
        sys.stderr.write("missing installed extension bundles\n")
        return 1
    if any((prefix / "lib").glob("libqjs*")):
        sys.stderr.write("thinking-runtime must not bundle QuickJS; host provides it\n")
        return 1

    smoke_build = work / "build"
    prefix_paths = [str(prefix)]
    if vcpkg_installed and vcpkg_triplet:
        prefix_paths.append(str(Path(vcpkg_installed) / vcpkg_triplet))
    configure = [
        "cmake",
        "-S",
        str(smoke_src),
        "-B",
        str(smoke_build),
        "-G",
        generator,
        f"-DCMAKE_PREFIX_PATH={';'.join(prefix_paths)}",
        f"-DTHINKING_SMOKE_QUICKJS_LIBRARY={qjs_library}",
        f"-DTHINKING_SMOKE_QUICKJS_INCLUDE_DIR={qjs_source}",
    ]
    if toolchain:
        configure.append(f"-DCMAKE_TOOLCHAIN_FILE={toolchain}")
    if xxhash_dir:
        configure.append(f"-DxxHash_DIR={xxhash_dir}")
    if curl_dir:
        configure.append(f"-DCURL_DIR={curl_dir}")
    run(configure)
    run(["cmake", "--build", str(smoke_build), "-j", "8"])

    def run_exe(name: str) -> str:
        candidates = [smoke_build / name, smoke_build / f"{name}.exe"]
        for candidate in candidates:
            if candidate.exists():
                return run([str(candidate)]).stdout
        raise SystemExit(f"smoke executable not found: {name}")

    kernel_out = run_exe("consumption_kernel_smoke")
    if "kernel " not in kernel_out:
        sys.stderr.write(f"unexpected consumption_kernel_smoke output: {kernel_out}\n")
        return 1
    smoke_out = run_exe("consumption_smoke")
    if "list sessions=0" not in smoke_out:
        sys.stderr.write(f"unexpected consumption_smoke output: {smoke_out}\n")
        return 1
    capi_out = run_exe("consumption_capi_smoke")
    if '"ok":true' not in capi_out or '"sessions":[]' not in capi_out:
        sys.stderr.write(f"unexpected consumption_capi_smoke output: {capi_out}\n")
        return 1
    print("consumption_smoke: PASS")
    print(kernel_out.strip())
    print(smoke_out.strip())
    print(capi_out.strip().splitlines()[-1])
    print(f"installed files: {sum(1 for p in prefix.rglob('*') if p.is_file())}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
