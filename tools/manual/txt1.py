#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""txt1.py —— 按 BCLYT 结构定位文本表（"txt1" 段），不靠猜编码。

为什么不能靠扫字节：
    BCLYT 里同时有结构名（"Panes"、"Materials"）和真正的显示文本。
    用 UTF-16LE 硬扫会把 "pane" 读成汉字（'慰ㅮL'），
    用 UTF-8 硬扫又会漏掉 UTF-16 的正文 —— 两条路都得到垃圾。

BCLYT 的真实结构（Nintendo 布局库）：
    0x00 "CLYT" | 0x04 BOM(0xFEFF) | 0x06 ver | 0x08 fileSize
    0x0C u16 headerSize | 0x0E u16 sectionCount | 0x10 偏移表(u32 × N)
    每段以 4 字节小写魔数开头，文本段是 "txt1"：
        +4  u16 count
        +6  count × u16 长度（字节，含结尾 \0）
        +.. 字符串数据（UTF-8，每条以 \0 结尾）

用法：
    python tools/manual/txt1.py                # 统计每页文本条数与字数
    python tools/manual/txt1.py -v Page_002    # 打印某一页的全部文本
    python tools/manual/txt1.py --dump-all     # 打印全部（很长）
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import darc
from lz10 import decompress

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, "..", "..", "app", "manual", "root",
                                    "Manual.bcma"))


def find_txt1(blob):
    """返回 (表起始偏移, [(偏移, 长度, 文本)]) ；找不到返回 (0, [])。"""
    i = blob.find(b"txt1")
    if i < 0:
        return 0, []
    count = int.from_bytes(blob[i + 4:i + 6], "little")
    if count <= 0 or count > 20000:
        return i, []
    base = i + 6 + count * 2
    out = []
    off = base
    for k in range(count):
        ln = int.from_bytes(blob[i + 6 + k * 2: i + 8 + k * 2], "little")
        if ln == 0 or off + ln > len(blob):
            break
        raw = blob[off:off + ln]
        try:
            txt = raw.split(b"\x00")[0].decode("utf-8")
        except UnicodeDecodeError:
            txt = raw.split(b"\x00")[0].decode("utf-8", "replace")
        out.append((off, ln, txt))
        off += ln
    return i, out


def walk_all():
    src = open(SRC, "rb").read()
    top = darc.read(src)
    for child in top.children:
        if child.is_dir or not child.name.endswith(".arc"):
            continue
        raw = child.data
        if raw[0] == 0x10:
            raw = decompress(raw)
        sub = darc.read(raw)
        for p, node in darc.walk(sub):
            if node.is_dir or not p.endswith(".bclyt"):
                continue
            yield child.name, p, node.data


def main():
    verbose = "-v" in sys.argv
    dump_all = "--dump-all" in sys.argv
    only = [a for a in sys.argv[1:] if not a.startswith("-")]

    tot_n = tot_c = 0
    for arc, p, data in walk_all():
        if only and not any(o in p for o in only):
            continue
        base, items = find_txt1(data)
        if not items:
            continue
        chars = sum(len(t) for _, _, t in items)
        tot_n += len(items)
        tot_c += chars
        print("=== %-22s %-40s %3d 条 / %4d 字"
              % (arc, p, len(items), chars))
        if verbose or dump_all:
            for off, ln, t in items:
                print("    [%05x] %2d字 %r" % (off, len(t), t))
    print("\n合计：%d 条 / %d 字" % (tot_n, tot_c))


if __name__ == "__main__":
    main()
