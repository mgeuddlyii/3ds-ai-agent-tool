#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""dump_text.py —— 把说明书里所有 UTF-16LE 文本抓出来（只读，不改任何东西）。

为什么需要它：make_manual.py 只会**整槽复制** JPN_ja_*，正文一个字都没翻；
要翻就得先知道原文到底是什么、有多长（长度决定能不能等长替换）。

用法：
    python tools/manual/dump_text.py            # 只统计（每个 arc 多少段 / 多少字）
    python tools/manual/dump_text.py -v         # 连内容一起打
    python tools/manual/dump_text.py -v Page_003
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import darc
from lz10 import decompress

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, "..", "..", "app", "manual", "root",
                                    "Manual.bcma"))


def utf8_runs(blob, min_chars=3):
    """扫出连续的 UTF-8 可读串，只保留**含假名或汉字**的。

    BCLYT 里的字符串是 UTF-8（不是 UTF-16 —— 文件头 "CLYT" 就是 ASCII）。
    用 UTF-16 去读会把 "pane" 读成汉字，得到一堆结构名冒充正文。
    只留含假名/汉字的，是为了把 Panes / Materials / Texture 这些
    ASCII 结构名过滤掉。
    """
    out = []
    i, n = 0, len(blob)
    while i < n:
        j = i
        chars = []
        while j < n:
            b = blob[j]
            if b == 0 or b < 0x20 or b == 0x7F:
                break
            if b < 0x80:
                chars.append(chr(b)); j += 1; continue
            ln = 2 if b < 0xE0 else (3 if b < 0xF0 else 4)
            if j + ln > n:
                break
            try:
                ch = blob[j:j+ln].decode("utf-8")
            except UnicodeDecodeError:
                break
            chars.append(ch); j += ln
        s = "".join(chars)
        hit = any(("\u3040" <= c <= "\u30ff") or ("\u4e00" <= c <= "\u9fff")
                  for c in s)
        if len(s) >= min_chars and hit:
            out.append((i, s, j - i + 1))
            i = j + 1
        else:
            i += 1
    return out


def _old_utf16(blob, min_chars=2):
    """扫出连续的 UTF-16LE 可读串。返回 [(偏移, 文本, 含结尾的字节数)]。

    判定故意保守：控制字符、代理对、私用区都当"不是文字"而断开 ——
    宁可少抓，也不要把二进制当文本翻掉。
    """
    out = []
    i, n = 0, len(blob)
    while i + 1 < n:
        j = i
        chars = []
        while j + 1 < n:
            cp = blob[j] | (blob[j + 1] << 8)
            if cp == 0:
                break
            if cp < 0x20 or (0x7F <= cp < 0xA0):
                break
            if 0xD800 <= cp <= 0xDFFF:
                break
            if 0xE000 <= cp <= 0xF8FF:      # 私用区
                break
            chars.append(chr(cp))
            j += 2
        if len(chars) >= min_chars:
            out.append((i, "".join(chars), j - i + 2))
            i = j + 2
        else:
            i += 2
    return out


def main():
    verbose = "-v" in sys.argv
    only = [a for a in sys.argv[1:] if not a.startswith("-")]

    src = open(SRC, "rb").read()
    top = darc.read(src)

    grand_seg = grand_chars = 0
    for child in top.children:
        if child.is_dir or not child.name.endswith(".arc"):
            continue
        raw = child.data
        if raw[0] == 0x10:
            raw = decompress(raw)
        sub = darc.read(raw)
        for p, node in darc.walk(sub):
            if node.is_dir:
                continue
            # ★ 只看 blyt（布局 = 文字所在）。timg 是图片二进制，
            #   扫进去会得到三十万字"假文本"，把真正要翻的淹没掉。
            if not p.endswith(".bclyt"):
                continue
            if only and not any(o in p for o in only):
                continue
            runs = utf8_runs(node.data)
            if not runs:
                continue
            chars = sum(len(t) for _, t, _ in runs)
            grand_seg += len(runs)
            grand_chars += chars
            print("=== %-24s %-34s %3d 段 / %4d 字"
                  % (child.name, p, len(runs), chars))
            if verbose:
                for off, t, nb in runs:
                    print("    [%05x] %3d字 %r" % (off, len(t), t))

    print("\n合计：%d 段 / %d 字" % (grand_seg, grand_chars))


if __name__ == "__main__":
    main()
