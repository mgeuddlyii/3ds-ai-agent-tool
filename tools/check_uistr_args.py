#!/usr/bin/env python3
"""
check_uistr_args.py —— 查「变参格式化调用」的**实参个数**与文案占位符是否对得上

── 这个脚本在防什么 ──
2026-12-04 真机事故：`sc_pickapi.c` 里有一句

    app_status_set(S(S0954));          /* 文案是 "「%s」→ %s / %s" */

三个占位符、零个实参。app_status_set 是变参函数，vsnprintf 于是把栈上的
垃圾当成 char* 去解引用 —— **按 A 选模型必崩**，而且崩溃现场跟"状态行"
半点关系都看不出来（崩在 libc 读非法地址）。

这类错误编译器**不会报**：S(...) 返回的是 const char*，
格式串不是字面量，-Wformat 管不到。所以只能静态查。

── 判据 ──
只查「第一个实参就是 S(Sxxxx)」的形式（那是唯一能静态对上号的写法）：
    实参个数  ==  该文案里 % 转换符的个数
少一个 = 读栈上垃圾 = 必崩 → FAIL
多给的**不报**（多余实参被忽略，无害）：报它只会让人去改一堆没问题的行。

── 例外 ──
注释里的调用会被先剥掉（否则文档里写一句示例就永远红）。

带 --selftest：拿两段人造代码验判据本身会不会误判/漏判。
"""

import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

TEMPLATE_C = os.path.join(ROOT, "shared", "uistr_table.c")
SOURCES = (glob.glob(os.path.join(ROOT, "app", "source", "**", "*.c"),
                     recursive=True)
           + glob.glob(os.path.join(ROOT, "shared", "*.c")))

# 变参的界面函数：第一个实参是 char* 格式串
#
# ★ APP 也要在这里：sysinfo.c 把"往固定缓冲追加一行"包成了 APP(...) 宏
#   （为了在 snprintf 之前夹住累计长度，见那里的注释）。宏展开后仍是
#   snprintf，但对**静态判据**来说它就是一个新名字 —— 不列进来，
#   那几处调用就从"被检查"变成了"没人看"，而少给一个实参在真机上
#   是直接读栈上垃圾。
FUNCS = ("app_status_set", "app_note", "APP")

# snprintf 家族：格式串是**第 3 个**实参（前两个是缓冲与长度）。
# 这条是补的：早先只查"第一个实参是格式串"的那两个函数，
# 于是 sysinfo.c 里一长串 snprintf(buf, cap, S(Sxxxx), ...) 从来没被看过。
PRINTF_FUNCS = ("snprintf", "vsnprintf")


def strip_comments(src):
    """去掉 // 与 /* */ 注释（保留字符串字面量里的内容）。"""
    out = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        if c == '"':                       # 字符串
            j = i + 1
            while j < n:
                if src[j] == "\\":
                    j += 2
                    continue
                if src[j] == '"':
                    j += 1
                    break
                j += 1
            out.append(src[i:j])
            i = j
        elif src.startswith("//", i):
            j = src.find("\n", i)
            i = n if j < 0 else j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            i = n if j < 0 else j + 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def convs(fmt):
    """格式串里 % 转换符的个数（%% 不算）。"""
    n, i = 0, 0
    while i < len(fmt):
        if fmt[i] == "%":
            if i + 1 < len(fmt) and fmt[i + 1] == "%":
                i += 2
                continue
            j = i + 1
            while j < len(fmt) and fmt[j] in "0123456789.-+ #lhzu":
                j += 1
            n += 1
            i = j
        else:
            i += 1
    return n


def load_formats():
    tab = open(TEMPLATE_C, encoding="utf-8", errors="replace").read()
    return {m.group(2): m.group(1)
            for m in re.finditer(r'"((?:[^"\\]|\\.)*)"\s*,\s*/\*\s*(S\d+)\s*\*/',
                                 tab)}


def count_args(rest):
    """rest = 第一个实参**之后**的文本（正则已经把分隔逗号吃掉了）。
    空 → 0 个后续实参；否则 1 + 顶层逗号数。"""
    rest = rest.strip()
    if not rest:
        return 0
    n = 1
    depth = 0
    instr = esc = False
    for ch in rest:
        if esc:
            esc = False
            continue
        if ch == "\\":
            esc = True
            continue
        if ch == '"':
            instr = not instr
            continue
        if instr:
            continue
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        elif ch == "," and depth == 0:
            n += 1
    return n


def split_args(call):
    """按**顶层**逗号切开实参列表。字符串里的逗号、括号里的逗号都不算。

    和 count_args 的区别：那个只要个数，这个要每一段。
    snprintf 家族得数"第 3 个是不是 S(...)"，光有总数不够。"""
    out = []
    cur = []
    depth = 0
    instr = esc = False
    for ch in call:
        if esc:
            cur.append(ch)
            esc = False
            continue
        if ch == "\\" and instr:
            cur.append(ch)
            esc = True
            continue
        if ch == '"':
            instr = not instr
            cur.append(ch)
            continue
        if instr:
            cur.append(ch)
            continue
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
        elif ch == "," and depth == 0:
            out.append("".join(cur))
            cur = []
            continue
        cur.append(ch)
    out.append("".join(cur))
    return out


def find_calls(src, func):
    """返回 [(offset, 实参文本)]。按括号配对切，不做语法分析。"""
    out = []
    pat = r"(?<![A-Za-z0-9_])" + re.escape(func) + r"\s*\("
    for m in re.finditer(pat, src):
        i = m.end()
        depth = 1
        while i < len(src) and depth:
            if src[i] == "(":
                depth += 1
            elif src[i] == ")":
                depth -= 1
            i += 1
        out.append((m.start(), src[m.end():i - 1]))
    return out


def scan(text, formats):
    """在一段源码里找不匹配的调用 → [(行号, 函数, id, 需要, 给了, 文案)]"""
    bad = []
    src = strip_comments(text)
    for func in FUNCS:
        for off, call in find_calls(src, func):
            m = re.match(r"\s*S\((S\d+)\)\s*(,|$)", call)
            if not m:
                continue            # 格式串不是 S(...)：交给别的判据
            fmt = formats.get(m.group(1))
            if fmt is None:
                continue
            need = convs(fmt)
            got = count_args(call[m.end():])
            if got < need:          # 只报"少给"，多给无害
                bad.append((src[:off].count("\n") + 1, func, m.group(1),
                            need, got, fmt[:46]))

    # snprintf(buf, cap, S(Sxxxx), ...) —— 格式串在第 3 位
    for func in PRINTF_FUNCS:
        for off, call in find_calls(src, func):
            args = split_args(call)
            if len(args) < 3:
                continue
            m = re.match(r"\s*S\((S\d+)\)\s*$", args[2])
            if not m:
                continue
            fmt = formats.get(m.group(1))
            if fmt is None:
                continue
            need = convs(fmt)
            got = len(args) - 3
            if got < need:
                bad.append((src[:off].count("\n") + 1, func, m.group(1),
                            need, got, fmt[:46]))
    return bad


SELFTEST = r'''
static void f(void)
{
    app_status_set(S(S0001));                     /* 0/3 → 应报 */
    app_status_set(S(S0001), a, b, c);            /* 3/3 → 不报 */
    app_note(S(S0002), x);                        /* 1/1 → 不报 */
    app_note(S(S0002));                           /* 0/1 → 应报 */
    app_note(S(S0003), x);                        /* 0/1，多给 → 不报 */
    APP(S(S0004), n);                             /* 1/1 → 不报 */
    APP(S(S0004));                                /* 0/1 → 应报 */
    snprintf(buf, sizeof buf, S(S0005), a, b);    /* 2/2 → 不报 */
    snprintf(buf, sizeof buf, S(S0005), a);       /* 1/2 → 应报 */
    mysnprintf(buf, sizeof buf, S(S0005));        /* 名字不匹配 → 不报 */
    /* app_status_set(S(S0001));  ← 注释里的不算 */
}
'''


def selftest():
    fmts = {"S0001": "「%s」→ %s / %s", "S0002": "%d 个", "S0003": "固定文案",
            "S0004": "%d 字节", "S0005": "%s 和 %s"}
    bad = scan(SELFTEST, fmts)
    got = sorted((b[2], b[3], b[4]) for b in bad)
    want = [("S0001", 3, 0), ("S0002", 1, 0), ("S0004", 1, 0), ("S0005", 2, 1)]
    if got != want:
        print("SELFTEST FAIL：期望 %s，实际 %s" % (want, got))
        return 1
    print("SELFTEST OK：少给参数报出来；多给、注释、名字相近的不误报")
    return 0


def main():
    if "--selftest" in sys.argv:
        return selftest()

    formats = load_formats()
    if not formats:
        print("FAIL：从 uistr_table.c 一条文案都没抠到 —— 判据基准缺失")
        return 1

    total_bad = 0
    checked = 0
    for path in sorted(SOURCES):
        try:
            text = open(path, encoding="utf-8", errors="replace").read()
        except OSError:
            continue
        checked += 1
        for line, func, sid, need, got, fmt in scan(text, formats):
            rel = os.path.relpath(path, ROOT)
            print("  FAIL  %s:%d  %s 需要 %d 个实参，给了 %d —— «%s»"
                  % (rel, line, sid, need, got, fmt))
            total_bad += 1

    if total_bad:
        print("== %d 处格式化调用实参不足（真机上必崩，见文件头）==" % total_bad)
        return 1
    print("uistr 实参：%d 个源文件，全部对得上" % checked)
    return 0


if __name__ == "__main__":
    sys.exit(main())
