#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
extract_cfa.py —— 从 CFA / 00000001.app 里把 RomFS 里的文件拆出来

── 为什么需要它 ──
要做 HOME 菜单那个「?」说明书，得先有一份**真实说明书**当格式模板
（BCMA = DARC + LZ11 + BCLYT，社区没有编辑器，只能照着样本改）。
本机没有 ctrtool，所以这里自己实现「CFA → RomFS → 文件」这一段：

    NCCH 头 0x1B0/0x1B4  →  RomFS 起点
    IVFC 头（0x5C 版）    →  level-3 数据起点与长度
    RomFS 元数据          →  目录表 / 文件表 / 文件数据

── 自测 ──
    python tools/manual/extract_cfa.py --self-test

拿项目自己的 `app/manual.cfa`（里面装着 259 字节的占位 Manual.bcma）
跑一遍，拆出来的字节必须与 `app/manual/root/Manual.bcma` **逐字节相同**，
并且 IVFC 三级哈希必须重算一致。这条自测不过，就不要拿它去拆别人的样本。

── 用法 ──
    python tools/manual/extract_cfa.py <cfa或app> <输出目录>
"""

import argparse
import hashlib
import os
import struct
import sys

BLOCK = 0x1000
MEDIA_UNIT = 0x200
HDR_PADDED = 0x60


class CfaError(Exception):
    pass


def _u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def _u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def _align(n, a):
    return ((n + a - 1) // a) * a


# ---------------------------------------------------------------- NCCH → RomFS
def ncch_romfs(data):
    """返回 RomFS 区（从 IVFC 头开始）。"""
    if len(data) < 0x200:
        raise CfaError("文件太小（%d 字节），不像 NCCH" % len(data))
    magic = data[0x100:0x104]
    if magic != b"NCCH":
        if magic == b"\x00\x00\x00\x00" or data[:4] != b"NCCH":
            raise CfaError(
                "0x100 处没有 NCCH magic（实际 %r）。\n"
                "    常见原因：这是**加密**的 .app（SD 卡上安装后的原始 content）。\n"
                "    办法：用 GodMode9 选中该 content → Copy to 0:/gm9/out (decrypt)，\n"
                "          导出的才是明文 CFA。" % magic)
        raise CfaError("这不是 NCSD/CCI，暂不支持（0x100 应为 NCCH）")
    # 裸 NCCH（.cfa / .cxi / .app）的 magic 就在 0x100，头从 0x100 起算；
    # 头部字段一律写成 base+偏移，将来要支持 NCSD 只改 base。
    base = 0
    off_units = _u32(data, base + 0x1B0)
    sz_units = _u32(data, base + 0x1B4)
    if off_units == 0 or sz_units == 0:
        raise CfaError("NCCH 头里 RomFS 偏移/大小为 0 —— 这不是 CFA（没有 RomFS）")
    off = off_units * MEDIA_UNIT
    size = sz_units * MEDIA_UNIT
    if off + size > len(data):
        raise CfaError("RomFS 区间 0x%X+0x%X 超出文件长度 0x%X"
                       % (off, size, len(data)))
    return data[off:off + size]


# ---------------------------------------------------------------- IVFC → L3
def ivfc_level3(romfs):
    """校验三级哈希并返回 level-3 数据。"""
    if romfs[:4] != b"IVFC":
        raise CfaError("RomFS 区开头不是 IVFC（实际 %r）" % romfs[:4])

    msz = _u32(romfs, 0x08)
    l1_sz = _u64(romfs, 0x14)
    l2_sz = _u64(romfs, 0x2C)
    l3_sz = _u64(romfs, 0x44)
    hdr_sz = _u32(romfs, 0x54)
    if hdr_sz != 0x5C:
        raise CfaError("IVFC 头大小 %d，本脚本只认 0x5C 版" % hdr_sz)

    p_master = HDR_PADDED
    p_l3 = _align(p_master + msz, BLOCK)
    p_l1 = _align(p_l3 + l3_sz, BLOCK)
    p_l2 = _align(p_l1 + l1_sz, BLOCK)
    if p_l2 + l2_sz > len(romfs):
        raise CfaError("IVFC 各段超出 RomFS 长度（文件被截断？）")

    master = romfs[p_master:p_master + msz]
    l3 = romfs[p_l3:p_l3 + l3_sz]
    l1 = romfs[p_l1:p_l1 + l1_sz]
    l2 = romfs[p_l2:p_l2 + l2_sz]

    def blocks_of(buf, size):
        """按 0x1000 切块，不足补零；只取前 size 字节的数组。"""
        out = []
        for i in range(0, _align(len(buf), BLOCK), BLOCK):
            chunk = buf[i:i + BLOCK]
            if len(chunk) < BLOCK:
                chunk = chunk + b"\x00" * (BLOCK - len(chunk))
            out.append(hashlib.sha256(chunk).digest())
        return b"".join(out)[:size]

    if blocks_of(l3, l2_sz) != l2:
        raise CfaError("L2 哈希与 L3 内容不符 —— RomFS 损坏或解析偏移错")
    if blocks_of(l2, l1_sz) != l1:
        raise CfaError("L1 哈希与 L2 不符")
    if blocks_of(l1, msz) != master:
        raise CfaError("master 哈希与 L1 不符")
    return l3


# ---------------------------------------------------------------- RomFS 目录
def romfs_files(l3):
    """返回 {相对路径: 字节}。"""
    hdr_size = _u32(l3, 0x00)
    if hdr_size != 0x28:
        raise CfaError("RomFS 头长 %d（应为 0x28）" % hdr_size)

    dir_meta_off = _u32(l3, 0x0C)
    dir_meta_sz = _u32(l3, 0x10)
    file_meta_off = _u32(l3, 0x1C)
    file_meta_sz = _u32(l3, 0x20)
    file_data_off = _u32(l3, 0x24)

    def entries(off, size, esz):
        out = []
        i = off
        end = off + size
        while i + esz <= end:
            e = bytes(l3[i:i + esz])
            nlen = _u32(e, 0x14) if esz == 0x18 else _u32(e, 0x1C)
            name = l3[i + esz:i + esz + nlen].decode("utf-16-le", "replace")
            name = name.rstrip("\x00")
            out.append((e, name))
            i += _align(esz + nlen, 4)
        return out

    dirs = entries(dir_meta_off, dir_meta_sz, 0x18)
    files = entries(file_meta_off, file_meta_sz, 0x20)
    if not dirs:
        raise CfaError("RomFS 里没有目录表（空镜像？）")

    result = {}

    def walk(di, prefix, depth):
        if depth > 32:
            raise CfaError("目录深度超过 32，疑似表结构解析错")
        d = dirs[di][0]
        fi = _u32(d, 0x0C)
        while fi != 0xFFFFFFFF and fi < len(files):
            fe = files[fi][0]
            fname = files[fi][1]
            doff = _u64(fe, 0x08)
            dsize = _u64(fe, 0x10)
            start = file_data_off + doff
            result[prefix + fname] = bytes(l3[start:start + dsize])
            fi = _u32(fe, 0x04)
        ci = _u32(d, 0x08)
        while ci != 0xFFFFFFFF and ci < len(dirs):
            walk(ci, prefix + dirs[ci][1] + "/", depth + 1)
            ci = _u32(dirs[ci][0], 0x04)

    walk(0, "", 0)
    return result


def extract(path):
    with open(path, "rb") as f:
        data = f.read()
    return romfs_files(ivfc_level3(ncch_romfs(data)))


# ---------------------------------------------------------------- 自测
def self_test():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(os.path.dirname(here))
    cfa = os.path.join(root, "app", "manual.cfa")
    expect_path = os.path.join(root, "app", "manual", "root", "Manual.bcma")

    print("自测 : 解析 %s" % os.path.relpath(cfa, root))
    ok = True

    def bad(msg):
        nonlocal ok
        ok = False
        print("   ✗ " + msg)

    if not os.path.exists(cfa):
        bad("找不到 manual.cfa（先跑 tools/manual/build_manual.py）")
        return False
    if not os.path.exists(expect_path):
        bad("找不到 app/manual/root/Manual.bcma")
        return False

    files = extract(cfa)
    print("   ✓ IVFC 三级哈希全部重算一致")
    print("   ✓ 拆出 %d 个文件：%s" % (len(files), ", ".join(sorted(files))))

    if list(files) != ["Manual.bcma"]:
        bad("文件清单应为 ['Manual.bcma']，实际 %r" % list(files))

    expect = open(expect_path, "rb").read()
    got = files.get("Manual.bcma", b"")
    if got != expect:
        bad("Manual.bcma 内容不符：拆出 %d 字节，磁盘上 %d 字节"
            % (len(got), len(expect)))
        for i in range(min(len(got), len(expect))):
            if got[i] != expect[i]:
                bad("第一个不同字节在 0x%X" % i)
                break
    else:
        print("   ✓ Manual.bcma 逐字节相同（%d 字节）" % len(got))

    print("自测 : %s" % ("通过" if ok else "失败"))
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src", nargs="?", help="CFA / .app 文件")
    ap.add_argument("outdir", nargs="?", help="输出目录")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--list", action="store_true", help="只列文件，不写盘")
    a = ap.parse_args()

    if a.self_test:
        return 0 if self_test() else 1
    if not a.src:
        ap.print_help()
        return 2

    try:
        files = extract(a.src)
    except CfaError as e:
        print("!! " + str(e))
        return 1

    if a.list or not a.outdir:
        for k in sorted(files):
            print("%9d  %s" % (len(files[k]), k))
        return 0

    os.makedirs(a.outdir, exist_ok=True)
    for k, v in files.items():
        p = os.path.join(a.outdir, k.replace("/", os.sep))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(v)
        print("%9d  %s" % (len(v), k))
    print("已写入 %s" % a.outdir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
