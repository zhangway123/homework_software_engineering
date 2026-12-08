#!/usr/bin/env python3
"""Run clang-tidy over all src/*.cpp files in parallel, saving raw logs.

Usage: python run_clang_tidy.py <project_root> <static_analysis_dir> [jobs]
"""
import concurrent.futures
import pathlib
import subprocess
import sys

CT = r"C:\Users\14691\tools\sa_pkgs\clang_tidy_pkg\clang_tidy\data\bin\clang-tidy.exe"


def main() -> int:
    project = pathlib.Path(sys.argv[1]).resolve()
    outdir = pathlib.Path(sys.argv[2]).resolve()
    jobs = int(sys.argv[3]) if len(sys.argv) > 3 else 4

    srcs = sorted((project / "src").rglob("*.cpp"))
    logs = outdir / "raw" / "clang_tidy"
    logs.mkdir(parents=True, exist_ok=True)

    def run(src: pathlib.Path) -> tuple[str, int, str]:
        rel = src.relative_to(project).as_posix()
        cmd = [
            CT, str(src),
            f"--config-file={outdir / 'clang-tidy.yaml'}",
            "--header-filter=.*",
            "--quiet",
            "--extra-arg=--target=x86_64-w64-windows-gnu",
            "--extra-arg=--gcc-toolchain=D:/msys64/mingw64",
            "--",
            "-Isrc",
            "-std=c++17",
            "-Wall",
            "-Wextra",
        ]
        proc = subprocess.run(
            cmd, cwd=project, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, encoding="utf-8", errors="replace",
        )
        (logs / (rel.replace("/", "__") + ".log")).write_text(proc.stdout, encoding="utf-8")
        return rel, proc.returncode, proc.stdout

    failures = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = {pool.submit(run, s): s for s in srcs}
        for fut in concurrent.futures.as_completed(futures):
            rel, rc, out = fut.result()
            n = out.count("warning:")
            print(f"[clang-tidy] {rel}: rc={rc} warnings={n}", flush=True)
            if rc != 0:
                failures += 1
    print(f"[clang-tidy] done: {len(srcs)} files, {failures} nonzero rc")
    return 0


if __name__ == "__main__":
    sys.exit(main())
