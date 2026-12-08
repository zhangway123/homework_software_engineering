#!/usr/bin/env python3
"""Aggregate clang-tidy raw logs: parse, dedupe, summarize.

Usage: python aggregate.py <project_root> <static_analysis_dir>
"""
import collections
import json
import pathlib
import re
import sys

DIAG_RE = re.compile(
    r"^(?P<file>.+?):(?P<line>\d+):(?P<col>\d+): "
    r"(?P<severity>warning|error|note): (?P<msg>.*?)"
    r"(?: \[(?P<check>-?[A-Za-z0-9_.,-]+)\])?$"
)


def norm_file(path: str, project: pathlib.Path) -> str:
    p = path.replace("\\", "/")
    proj = str(project).replace("\\", "/")
    if p.lower().startswith(proj.lower() + "/"):
        p = p[len(proj) + 1:]
    # clang-tidy sometimes prints paths relative to cwd
    p = p.lstrip("./")
    return p


def main() -> int:
    project = pathlib.Path(sys.argv[1]).resolve()
    sa = pathlib.Path(sys.argv[2]).resolve()
    logs = sorted((sa / "raw" / "clang_tidy").glob("*.log"))

    findings = {}
    for log in logs:
        text = log.read_text(encoding="utf-8", errors="replace")
        for raw in text.splitlines():
            m = DIAG_RE.match(raw.strip())
            if not m or m.group("severity") == "note":
                continue
            check = m.group("check") or "clang-diagnostic"
            key = (
                norm_file(m.group("file"), project),
                int(m.group("line")),
                int(m.group("col")),
                check,
                m.group("msg"),
            )
            if key in findings:
                findings[key]["count"] += 1
            else:
                findings[key] = {
                    "file": key[0], "line": key[1], "col": key[2],
                    "check": check, "message": m.group("msg"), "count": 1,
                }

    items = sorted(findings.values(), key=lambda d: (d["file"], d["line"], d["check"]))
    out = sa / "clang_tidy_findings.json"
    out.write_text(json.dumps(items, ensure_ascii=False, indent=2), encoding="utf-8")

    by_check = collections.Counter(i["check"] for i in items)
    by_file = collections.Counter(i["file"] for i in items)
    print(f"unique clang-tidy findings: {len(items)} (from {len(logs)} TUs)")
    print("\n-- by check --")
    for k, v in by_check.most_common():
        print(f"{v:5d}  {k}")
    print("\n-- by file --")
    for k, v in by_file.most_common():
        print(f"{v:5d}  {k}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
