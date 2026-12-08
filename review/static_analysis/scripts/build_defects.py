#!/usr/bin/env python3
"""Merge all static-analysis tool outputs into one triaged defect table (CSV)."""
import csv
import json
import pathlib
import re
import sys

# check id -> (category, severity, verdict, note)
CT_MAP = {
    "bugprone-narrowing-conversions": (
        "类型安全 / 整数窄化", "P2", "确认缺陷",
        "long long 主键写入 int 字段，超出 INT_MAX 时截断且转换为实现定义行为"),
    "bugprone-unchecked-string-to-number-conversion,cert-err34-c": (
        "输入验证 / 未检查转换", "P3", "确认缺陷",
        "atoi 不报告错误，溢出为 UB；非法前缀会被部分接受"),
    "clang-analyzer-optin.core.EnumCastOutOfRange": (
        "枚举值范围", "P4", "误报（设计意图）",
        "Role 为位掩码，3 = Buyer|Seller 是合法组合；建议显式命名组合值"),
    "concurrency-mt-unsafe": (
        "并发安全", "P4", "误报（上下文单线程）",
        "getenv 均在创建线程池/后台线程之前调用，实际无并发访问"),
    "cppcoreguidelines-special-member-functions": (
        "对象语义 / Rule of Five", "P3", "潜在风险",
        "析构函数与拷贝语义不一致；ClientConnection 浅拷贝会导致 double closesocket"),
    "cppcoreguidelines-pro-type-vararg": (
        "可移植性 / C 可变参数", "P4", "建议优化",
        "printf 非类型安全，建议改用 iostream/fmt"),
    "bugprone-signed-bitwise": (
        "整数位运算", "P4", "误报（整型提升）",
        "操作数均为小范围无符号值经整型提升为 int，不产生实际缺陷"),
    "bugprone-implicit-widening-of-multiplication-result": (
        "整数运算", "P4", "误报（数值范围安全）",
        "乘法结果远小于 INT_MAX，尚未溢出即被拓宽"),
    "performance-unnecessary-value-param": (
        "性能 / 参数传递", "P3", "建议优化",
        "按值传参产生额外拷贝，可改 const&（部分工厂函数按值接收是有意拷贝）"),
    "performance-use-std-move": (
        "性能 / 拷贝消除", "P3", "建议优化",
        "candidate 之后不再使用，可 std::move"),
    "performance-enum-size": (
        "性能 / 内存布局", "P4", "建议优化",
        "枚举底层类型过大，可显式指定较小底层类型"),
    "performance-faster-string-find,performance-prefer-single-char-overloads": (
        "性能 / 字符串查找", "P4", "建议优化",
        "单字符查找使用 string 重载，建议用 char 重载"),
    "portability-avoid-pragma-once": (
        "可移植性 / 头文件保护", "P4", "误报（本项目目标编译器均支持）",
        "工程使用 MinGW GCC/MSVC/Clang，均支持 #pragma once"),
    "readability-redundant-member-init": (
        "可读性 / 冗余初始化", "P4", "建议优化",
        "构造函数初始化列表重复了默认成员初始化"),
    "readability-else-after-return": (
        "可读性 / 控制流", "P4", "建议优化",
        "return 之后的 else 可以省略"),
}

CPP_MAP = {
    "uninitMemberVarNoCtor": (
        "未初始化成员", "P3", "潜在风险",
        "聚合类型无默认成员初始化；当前均经 create() 全量赋值，但默认构造后读取即为 UB"),
    "uninitMemberVar": (
        "未初始化成员", "P4", "误报",
        "Sha256::buffer_ 在 reset() 后由 update/final 完整写入，transform 读取前已全部赋值"),
    "passedByValue": (
        "性能 / 参数传递", "P3", "建议优化",
        "大型对象按值传参，建议 const&"),
    "useStlAlgorithm": (
        "可读性 / STL 用法", "P4", "建议优化",
        "手写循环可用 STL 算法表达"),
    "functionStatic": (
        "可读性 / 成员函数", "P4", "建议优化",
        "成员函数不访问 this，可声明为 static"),
    "constVariableReference": (
        "可读性 / const 正确性", "P4", "建议优化",
        "只读引用可加 const"),
    "variableScope": (
        "可读性 / 变量作用域", "P4", "建议优化",
        "变量作用域可缩小"),
    "shadowVariable": (
        "可读性 / 变量遮蔽", "P3", "潜在风险",
        "内层 query 遮蔽外层同名变量，后续维护易误用"),
    "funcArgNamesDifferent": (
        "可维护性 / 声明一致性", "P3", "建议优化",
        "声明与定义的参数名不一致（port / listenPort）"),
}

CPP_TS_MAP = {
    "threadsafety-unsafe-call": (
        "并发安全", "P4", "误报",
        "addon 将成员函数 login 误认作 POSIX login()"),
    "threadsafety-threadsafety": (
        "并发安全", "P4", "误报",
        "函数内 static 只读指针，C++11 起初始化线程安全且之后只读"),
}

GCC_MAP = {
    "-Wanalyzer-fd-leak": (
        "资源管理 / socket", "P4", "误报",
        "分析器未建模 ClientConnection 的 RAII 关闭与 accept 循环；listener 在各错误分支均已 closesocket"),
    "-Wanalyzer-fd-use-without-check": (
        "资源管理 / socket", "P4", "误报",
        "INVALID_SOCKET 分支已提前 return，分析器对句柄哨兵值建模不足"),
    "-Wanalyzer-use-of-uninitialized-value": (
        "未初始化值", "P4", "误报（库内部）",
        "告警路径位于 libstdc++ basic_string/deque 内联实现，属 GCC -fanalyzer 已知误报"),
    "-Wanalyzer-malloc-leak": (
        "内存泄漏", "P4", "误报（库内部）",
        "告警路径位于 libstdc++ __new_allocator，分析器未建模 unordered_map 的析构释放"),
}


def norm(path: str) -> str:
    return path.replace("\\", "/").replace("./", "")


def main() -> int:
    project = pathlib.Path(sys.argv[1]).resolve()
    sa = pathlib.Path(sys.argv[2]).resolve()
    rows = []

    # 1) clang-tidy
    items = json.loads((sa / "clang_tidy_findings.json").read_text(encoding="utf-8"))
    for it in items:
        cat, sev, verdict, note = CT_MAP.get(
            it["check"], ("其他", "P4", "建议优化", ""))
        # 只有 ClientConnection 同时拥有资源与裸析构，浅拷贝是实质风险；
        # 其余类型拷贝语义由成员/基类自然约束（mutex/thread 等），仅为规范建议。
        if (it["check"] == "cppcoreguidelines-special-member-functions"
                and not (it["file"] == "src/ui/WebUI.cpp" and it["line"] == 58)):
            sev, verdict = "P4", "建议优化"
            note = "拷贝语义由成员/基类自动约束（或已显式 delete），无实际浅拷贝风险；属规范完善建议"
        rows.append({
            "tool": "clang-tidy 23.1.6",
            "check_id": it["check"],
            "category": cat,
            "severity": sev,
            "verdict": verdict,
            "file": it["file"],
            "line": it["line"],
            "col": it["col"],
            "count": it["count"],
            "message": it["message"],
            "note": note,
        })

    # 2) cppcheck
    cpp_re = re.compile(
        r"^(?P<file>.+?):(?P<line>\d+):(?P<col>\d+): "
        r"(?P<sev>error|warning|style|performance|portability|information): "
        r"(?P<id>[A-Za-z0-9_-]+): (?P<msg>.*)$")
    for raw in (sa / "raw" / "cppcheck" / "cppcheck.txt").read_text(
            encoding="utf-8", errors="replace").splitlines():
        m = cpp_re.match(raw.strip())
        if not m or m.group("id") == "checkersReport":
            continue
        cat, sev, verdict, note = CPP_MAP.get(
            m.group("id"), ("其他", "P4", "建议优化", ""))
        rows.append({
            "tool": "cppcheck 2.22.0",
            "check_id": m.group("id"),
            "category": cat,
            "severity": sev,
            "verdict": verdict,
            "file": norm(m.group("file")),
            "line": int(m.group("line")),
            "col": int(m.group("col")),
            "count": 1,
            "message": m.group("msg"),
            "note": note,
        })

    # 3) cppcheck threadsafety addon
    for raw in (sa / "raw" / "cppcheck" / "threadsafety.txt").read_text(
            encoding="utf-8", errors="replace").splitlines():
        m = cpp_re.match(raw.strip())
        if not m or not m.group("id").startswith("threadsafety-"):
            continue
        cat, sev, verdict, note = CPP_TS_MAP.get(
            m.group("id"), ("其他", "P4", "误报", ""))
        rows.append({
            "tool": "cppcheck 2.22.0 (threadsafety)",
            "check_id": m.group("id"),
            "category": cat,
            "severity": sev,
            "verdict": verdict,
            "file": norm(m.group("file")),
            "line": int(m.group("line")),
            "col": int(m.group("col")),
            "count": 1,
            "message": m.group("msg"),
            "note": note,
        })

    # 4) gcc -fanalyzer (aggregate by category; source-located fd warnings kept individually)
    gcc_logs = sorted((sa / "raw" / "gcc_analyzer").glob("*.log"))
    gcc_re = re.compile(
        r"^(?P<file>(?:src|[A-Za-z]:)[^:]*):(?P<line>\d+):(?P<col>\d+): "
        r"warning: (?P<msg>.*?) \[(?P<w>-Wanalyzer-[a-z-]+)\]$")
    uninit_count = 0
    malloc_count = 0
    fd_rows = []
    for log in gcc_logs:
        for raw in log.read_text(encoding="utf-8", errors="replace").splitlines():
            m = gcc_re.match(raw.strip())
            if not m:
                # 无源码定位的告警头（cc1plus.exe: warning: ...）同样计入原始条数
                if (raw.startswith("cc1plus.exe: warning:")
                        and "-Wanalyzer-use-of-uninitialized-value" in raw):
                    uninit_count += 1
                continue
            w = m.group("w")
            if w == "-Wanalyzer-use-of-uninitialized-value":
                uninit_count += 1
            elif w == "-Wanalyzer-malloc-leak":
                malloc_count += 1
            else:
                cat, sev, verdict, note = GCC_MAP[w]
                fd_rows.append((m.group("file"), int(m.group("line")),
                                int(m.group("col")), m.group("msg"), w,
                                cat, sev, verdict, note))
    for f, ln, col, msg, w, cat, sev, verdict, note in fd_rows:
        rows.append({
            "tool": "g++ 14.2 -fanalyzer", "check_id": w, "category": cat,
            "severity": sev, "verdict": verdict, "file": norm(f),
            "line": ln, "col": col, "count": 1, "message": msg, "note": note,
        })
    for w, cnt in (("-Wanalyzer-use-of-uninitialized-value", uninit_count),
                   ("-Wanalyzer-malloc-leak", malloc_count)):
        cat, sev, verdict, note = GCC_MAP[w]
        rows.append({
            "tool": "g++ 14.2 -fanalyzer", "check_id": w, "category": cat,
            "severity": sev, "verdict": verdict, "file": "(libstdc++ 内联路径)",
            "line": 0, "col": 0, "count": cnt,
            "message": "合并统计（原始告警行数，全部位于标准库内部）",
            "note": note,
        })

    out = sa / "defects.csv"
    with out.open("w", newline="", encoding="utf-8-sig") as fh:
        writer = csv.DictWriter(fh, fieldnames=[
            "id", "tool", "check_id", "category", "severity", "verdict",
            "file", "line", "col", "count", "message", "note"])
        writer.writeheader()
        for i, r in enumerate(rows, 1):
            r["id"] = f"SA-{i:03d}"
            writer.writerow({"id": r["id"], "tool": r["tool"],
                             "check_id": r["check_id"],
                             "category": r["category"], "severity": r["severity"],
                             "verdict": r["verdict"], "file": r["file"],
                             "line": r["line"], "col": r["col"],
                             "count": r["count"], "message": r["message"],
                             "note": r["note"]})
    print(f"wrote {out} with {len(rows)} rows")

    # quick stats
    import collections
    print(collections.Counter(r["verdict"] for r in rows))
    print(collections.Counter(r["severity"] for r in rows))
    return 0


if __name__ == "__main__":
    sys.exit(main())
