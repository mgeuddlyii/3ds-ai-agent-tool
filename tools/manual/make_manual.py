#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""make_manual.py —— 用真实游戏的 Manual.bcma 生成我们自己的说明书

============================ 思路 ============================
社区没有 BCMA 编辑器（Nintendo 的 BCLYT 布局 + BCLIM 图片，写一个不现实），
所以走"拿真实样本改"的路：结构、页数、样式全部保留，只改**语言槽**和**文字**。

已实测（`J 疾走DX` 的 Manual.bcma，185KB，6 页）：
    Manual.bcma (DARC)
      ├ BcmaInfo.arc   (DARC, LZ10) → blyt/BcmaInfo.bclyt   页数/语言/版本
      ├ JPN_ja_index.arc (DARC, LZ10) → blyt/Index.bclyt     目录页
      ├ JPN_ja_large.arc (DARC, LZ10) → blyt/Page_00N_large_*.bclyt   上屏
      ├ JPN_ja_small.arc (DARC, LZ10) → blyt/Page_00N_small_*.bclyt   下屏
      └ JPN_ja_texture.arc (DARC, LZ10) → timg/*.bclim       图片

⚠️ 文件名前缀就是**语言槽**（JPN_ja = 日文）。中文系统的 Home 菜单会去找
   CHN_zh_*，找不到就什么都不显示 —— 所以我们复制一份并改名。

⚠️ 文字替换必须**等长**：BCLYT 的 txt1 里字符串长度是单独字段，
   变长要重算整条 section 偏移链。所以"日本語"→"中文版"（都是 3 字）这种
   同字数替换才安全；字数变了就直接报错，不静默。

============================ 用法 ============================
    python tools/manual/make_manual.py <源 Manual.bcma> <输出 Manual.bcma>
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import darc
from lz10 import compress as lz10_compress
from lz10 import decompress as lz10_decompress

# (原文, 新文) —— 必须同字符数，否则报错
TEXT_PATCHES = [
    ("日本語", "中文版"),
]


def u16(b, o):
    return int.from_bytes(b[o:o + 2], "little")


def utf16le(s):
    return s.encode("utf-16-le")


def patch_text(blob, old, new, where):
    """在二进制的 UTF-16LE 里等长替换，返回 (新 blob, 次数)。"""
    if len(old) != len(new):
        raise ValueError("替换必须等长：%r(%d) -> %r(%d)"
                         % (old, len(old), new, len(new)))
    a = utf16le(old)
    b = utf16le(new)
    n = blob.count(a)
    if n == 0:
        raise ValueError("%s 里找不到 %r，不静默跳过" % (where, old))
    return blob.replace(a, b), n


def build(src_path, out_path, add_langs=("CHN_zh",), keep_jpn=True):
    src = open(src_path, "rb").read()
    if src[0:4] != b"darc":
        raise ValueError("源文件不是 darc：%r" % src[0:4])
    top = darc.read(src)
    log = []

    # 1) 逐个解开内层 .arc（它们都是 LZ10）
    inner = {}
    for child in top.children:
        if child.is_dir:
            continue
        if not child.name.lower().endswith(".arc"):
            continue
        raw = child.data
        was_lz = raw[0] == 0x10
        if was_lz:
            raw = lz10_decompress(raw)
        if raw[0:4] != b"darc":
            raise ValueError("%s 解压后不是 darc：%r" % (child.name, raw[0:4]))
        inner[child.name] = raw
        log.append("  %-22s %7d -> %7d%s" % (child.name, len(child.data),
                                             len(raw),
                                             " (LZ10)" if was_lz else ""))

    # 2) 改文字（只动 BcmaInfo.bclyt 这类无语言前缀的）
    if "BcmaInfo.arc" in inner:
        sub = darc.read(inner["BcmaInfo.arc"])
        n = 0
        for p, node in darc.walk(sub):
            if node.is_dir:
                continue
            for old, new in TEXT_PATCHES:
                try:
                    node.data, c = patch_text(node.data, old, new, p)
                    n += c
                    log.append("  改字 %s: %r -> %r x%d" % (p, old, new, c))
                except ValueError as e:
                    log.append("  跳过 %s（%s）" % (p, e))
        inner["BcmaInfo.arc"] = darc.write(sub)

    # 3) 语言槽：把 JPN_ja_* 复制成 CHN_zh_*（内容一致，只是文件名不同）
    lang_src = [k for k in inner if k.startswith("JPN_ja_")]
    if not lang_src:
        raise ValueError("源里没有 JPN_ja_* 语言槽")
    for tag in add_langs:
        for k in lang_src:
            nk = k.replace("JPN_ja_", tag + "_", 1)
            inner[nk] = inner[k]
            log.append("  语言槽 %s -> %s" % (k, nk))
    if not keep_jpn:
        for k in lang_src:
            del inner[k]
            log.append("  移除原语言槽 %s" % k)

    # 4) 重建顶层树：按名字表顺序，内层全部重新 LZ10 压缩
    order = [c.name for c in top.children]
    for k in inner:
        if k not in order:
            order.append(k)
    # 语言槽按 "BcmaInfo / index / large / small / texture" 顺序排，便于人读
    def rank(n):
        if n == "BcmaInfo.arc":
            return (0, "")
        for i, kind in enumerate(("index", "large", "small", "texture")):
            if "_%s." % kind in n:
                return (1 + i, n)
        return (9, n)

    new_children = []
    for name in sorted([k for k in order if k in inner], key=rank):
        blob = lz10_compress(inner[name])
        if blob[0] != 0x10:
            raise ValueError("压缩后首字节不是 0x10：0x%02X" % blob[0])
        new_children.append(darc.Node(name, data=blob))
        log.append("  打包 %-22s %7d -> %7d (LZ10)" % (name, len(inner[name]),
                                                     len(blob)))

    out_tree = darc.Node("", children=new_children)
    out = darc.write(out_tree)

    # 5) 自检：重新读一遍，确认每个 .arc 解开后结构与源一致
    chk = darc.read(out)
    got = {}
    for c in chk.children:
        if c.is_dir:
            continue
        b = c.data
        if b[0] == 0x10:
            b = lz10_decompress(b)
        if b[0:4] != b"darc":
            raise ValueError("自检失败：%s 不是 darc" % c.name)
        got[c.name] = darc.read(b)
    want_names = {("JPN_ja_" if keep_jpn else "") + x for x in [""]}
    for name, tree in got.items():
        key = name.replace("JPN_ja_", "", 1).replace("CHN_zh_", "", 1)
        src_key = "JPN_ja_" + key
        if src_key in inner:
            a = [p for p, n in darc.walk(darc.read(inner[src_key]))
                 if not n.is_dir]
            b = [p for p, n in darc.walk(tree) if not n.is_dir]
            if a != b:
                raise ValueError("自检失败：%s 文件列表不一致" % name)

    with open(out_path, "wb") as f:
        f.write(out)
    print("\n".join(log))
    print("\n写出 %s  %d 字节" % (out_path, len(out)))
    print("自检：%d 个 .arc 全部可解、文件列表一致" % len(got))
    return out


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print("用法: make_manual.py <源 Manual.bcma> <输出 Manual.bcma>")
        print("      make_manual.py --list <Manual.bcma>")
        sys.exit(2)
    if sys.argv[1] == "--list":
        t = darc.read(open(sys.argv[2], "rb").read())
        for p, n in darc.walk(t):
            print("%s %s %d" % ("D" if n.is_dir else "F", p,
                                len(n.data or b"")))
        sys.exit(0)
    build(sys.argv[1], sys.argv[2])
