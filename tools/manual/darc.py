#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""darc.py —— 3DS DARC 归档的读 / 写（纯 Python）

── 为什么自己写 ──
bcmatools 的 creator.py 依赖 nlzss3（C 扩展），本机没有 x86 编译器装不上。
而说明书 BCMA 的结构是 DARC 套 DARC，要改文件名/换内容就必须能重打包。

── 结构（3dbrew/DARC，全部小端）──
    header 0x1C：
        0x00 "darc" | 0x04 u16 BOM 0xFEFF | 0x06 u16 hdr_len(0x1C)
        0x08 u32 version | 0x0C u32 file_len | 0x10 u32 file_table_off
        0x14 u32 file_table_len（含名字表）| 0x18 u32 data_off
    文件表：每项 3×u32 =（name_off, data_off, size）
        name_off 高位 0x01000000 = 目录；低 24 位是相对**名字表起点**的字节偏移
        目录的 size = 该目录在表里的**结束索引**（不含）
    名字：UTF-16LE + u16 0

⚠️ 实测出来的两条规矩（0.99.2 / 疾走DX 两份样本都吻合）：
    1. 顶层只有 **2 个特殊条目**：idx0 = "null"（root 自身），idx1 = "."（root 的 "."）
       —— **子目录没有自己的 "." 条目**，它的子项直接从 i+1 开始。
       （一开始我按"NARC 习惯"从 i+2 找，结果单文件目录被读成空目录。）
    2. 文件数据按 0x80 对齐；data_off 按 0x10 对齐。
"""
import struct


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def _utf16z(b, o):
    out = []
    while o + 1 < len(b):
        c = u16(b, o)
        if c == 0:
            break
        out.append(chr(c))
        o += 2
    return "".join(out)


class Node:
    """目录树节点。dir=True 时 children 有值，否则 data 有值。"""

    def __init__(self, name, data=None, children=None):
        self.name = name
        self.data = data
        self.children = children
        self.is_dir = children is not None

    def __repr__(self):
        if self.is_dir:
            return "<D %s (%d)>" % (self.name, len(self.children))
        return "<F %s %d>" % (self.name, len(self.data))


def read(blob, with_offsets=False):
    """解析一个 darc，返回 (root Node, 原始 offset 信息)。"""
    if blob[0:4] != b"darc":
        raise ValueError("不是 darc：%r" % blob[0:4])
    hdr_len = u16(blob, 0x06)
    ft_off = u32(blob, 0x10)
    ft_len = u32(blob, 0x14)
    data_off = u32(blob, 0x18)
    n = u32(blob, ft_off + 8)          # idx0 的 size = 总条目数
    if not (2 <= n <= 0x4000):
        raise ValueError("条目数 %d 不合理" % n)
    name_base = ft_off + n * 12
    if name_base > ft_off + ft_len:
        raise ValueError("名字表起点 0x%X 超出表区 0x%X"
                         % (name_base, ft_off + ft_len))
    ents = []
    for i in range(n):
        o = ft_off + i * 12
        no = u32(blob, o)
        is_dir = bool(no & 0x01000000)
        name = _utf16z(blob, name_base + (no & 0xFFFFFF))
        ents.append({"name": name, "dir": is_dir,
                     "off": u32(blob, o + 4), "size": u32(blob, o + 8),
                     "name_off": no & 0xFFFFFF})

    def build(start, end):
        """把一个目录的子项区间转成 Node 列表。"""
        out = []
        i = start
        while i < end:
            e = ents[i]
            if e["dir"]:
                kids = build(i + 1, e["size"])
                out.append(Node(e["name"], children=kids))
                i = e["size"]
            else:
                out.append(Node(e["name"], data=blob[e["off"]:
                                                     e["off"] + e["size"]]))
                i += 1
        return out

    root = Node("", children=build(2, n))
    info = {"hdr_len": hdr_len, "ft_off": ft_off, "ft_len": ft_len,
            "data_off": data_off, "n": n, "name_base": name_base}
    return (root, info) if with_offsets else root


def _flatten(node, out):
    """深度优先展平：每个目录条目后面紧跟它的子项，size = 结束索引。"""
    me = len(out)
    ent = {"name": node.name, "dir": node.is_dir, "data": node.data}
    out.append(ent)
    if node.is_dir:
        for c in node.children:
            _flatten(c, out)
        ent["size"] = len(out)
    return me


def _encode_name(s):
    return s.encode("utf-16-le") + b"\x00\x00"


def write(root, align_file=0x80, align_data=0x10, version=0x01000000):
    """把 Node 树打包成 darc 字节串。"""
    ents = []
    # idx0 = root 自身（名字为空），idx1 = "."
    _flatten(root, ents)
    ents[0]["name"] = ""            # root 的 name 为空
    ents.insert(1, {"name": ".", "dir": True, "size": len(ents) + 1})
    # 修正所有指向 root 结束的 size（插入 "." 后整体 +1）
    for e in ents:
        if e["dir"] and e["size"] is not None:
            e["size"] += 1
    ents[0]["size"] = len(ents)
    ents[1]["size"] = len(ents)
    n = len(ents)

    # 名字表
    names = b""
    name_off = {}
    for e in ents:
        name_off[id(e)] = len(names)
        names += _encode_name(e["name"])

    ft_off = 0x1C
    ft_len = n * 12 + len(names)
    data_off = ft_off + ft_len
    data_off = (data_off + align_data - 1) // align_data * align_data

    # 数据区
    body = b""
    for e in ents:
        if not e["dir"]:
            e["off"] = data_off + len(body)
            body += e["data"]
            pad = (-len(body)) % align_file
            body += b"\x00" * pad
        else:
            e["off"] = 0

    total = data_off + len(body)
    out = bytearray()
    out += b"darc"
    out += struct.pack("<H", 0xFEFF)
    out += struct.pack("<H", 0x1C)
    out += struct.pack("<I", version)
    out += struct.pack("<I", total)
    out += struct.pack("<I", ft_off)
    out += struct.pack("<I", ft_len)
    out += struct.pack("<I", data_off)
    assert len(out) == 0x1C, len(out)
    for e in ents:
        no = name_off[id(e)]
        if e["dir"]:
            no |= 0x01000000
            sz = e["size"]
        else:
            sz = len(e["data"])
        out += struct.pack("<III", no, e["off"], sz)
    out += names
    # 名字表到 data 区之间可能有对齐填充（实测 0.99.2 的 BCMA 是 4 字节）
    out += b"\x00" * (data_off - len(out))
    assert len(out) == data_off, (len(out), data_off)
    out += body
    return bytes(out)


def walk(node, prefix=""):
    """遍历，yield (路径, Node)。"""
    for c in node.children:
        p = prefix + c.name
        if c.is_dir:
            yield p + "/", c
            yield from walk(c, p + "/")
        else:
            yield p, c


def find(node, path):
    """按 'a/b/c' 找节点。"""
    cur = node
    for part in [x for x in path.split("/") if x]:
        hit = [c for c in cur.children if c.name == part]
        if not hit:
            raise KeyError("找不到 %s（在 %r 下）" % (part, cur.name))
        cur = hit[0]
    return cur
