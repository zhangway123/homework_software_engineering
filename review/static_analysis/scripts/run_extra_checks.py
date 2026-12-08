#!/usr/bin/env python3
"""Supplementary clang-tidy pass with targeted bug-oriented checks."""
import concurrent.futures
import pathlib
import subprocess
import sys

CT = r"C:\Users\14691\tools\sa_pkgs\clang_tidy_pkg\clang_tidy\data\bin\clang-tidy.exe"
CHECKS = ",".join([
    "-*",
    "readability-suspicious-call-argument",
    "readability-misplaced-array-index",
    "readability-duplicate-include",
    "readability-redundant-declaration",
    "readability-avoid-nested-conditional-operator",
    "readability-const-return-type",
    "readability-simplify-boolean-expr",
    "readability-static-definition-in-anonymous-namespace",
    "bugprone-exception-escape",
    "bugprone-unhandled-self-assignment",
    "bugprone-move-forwarding-reference",
    "bugprone-dangling-handle",
    "bugprone-suspicious-semicolon",
    "bugprone-macro-parentheses",
])


def main() -> int:
    project = pathlib.Path(sys.argv[1]).resolve()
    outdir = pathlib.Path(sys.argv[2]).resolve()
    jobs = int(sys.argv[3]) if len(sys.argv) > 3 else 6

    srcs = sorted((project / "src").rglob("*.cpp"))
    logs = outdir / "raw" / "clang_tidy_extra"
    logs.mkdir(parents=True, exist_ok=True)

    def run(src: pathlib.Path):
        rel = src.relative_to(project).as_posix()
        cmd = [
            CT, str(src),
            f"--checks={CHECKS}",
            "--header-filter=.*",
            "--quiet",
            "--extra-arg=--target=x86_64-w64-windows-gnu",
            "--extra-arg=--gcc-toolchain=D:/msys64/mingw64",
            "--", "-Isrc", "-std=c++17", "-Wall", "-Wextra",
        ]
        proc = subprocess.run(cmd, cwd=project, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True,
                              encoding="utf-8", errors="replace")
        (logs / (rel.replace("/", "__") + ".log")).write_text(proc.stdout, encoding="utf-8")
        return rel, proc.returncode, proc.stdout

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        for rel, rc, out in (f.result() for f in
                             [pool.submit(run, s) for s in srcs]):
            print(f"[extra] {rel}: rc={rc} warnings={out.count('warning:')}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
