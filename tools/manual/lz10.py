#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
lz10.py —— 纯 Python 的 Nintendo LZ10 压缩 / 解压

── 为什么要自己写 ──
bcmatools 的 `creator.py` 依赖 `nlzss3`，那是个 C 扩展，本机没有 x86 编译器
（只有 devkitARM 的 ARM 交叉编译器），`pip install` 直接失败。
而说明书 BCMA 内层的每个 DARC 都是 **LZ10**（首字节 0x10）压缩的
—— 依据：bcmatools 自带的解码器 `internal/lzss3_dec.py` 只认 0x10，
     nlzss3 头文件里 `#define CMD_CODE_10 0x10`。

── 格式 ──
    头 4 字节：0x10 + 解压后长度（3 字节小端，0x00FFFFFF 表示未知）
    主体：每 8 个 token 前面一个标志字节，**高位在前**；
          bit=1 → 2 字节回溯引用，bit=0 → 1 字节字面量
    引用：len  = (b1 >> 4) + 3          （3..18）
          disp = ((b1 & 0x0F) << 8) | b2（0..0xFFF，实际回退 disp+1 字节）

── 自测 ──
    python tools/manual/lz10.py --self-test
压 → 解 必须逐字节回原；同时和 bcmatools 的解码器对照（若临时目录里还在）。
"""

import os
import struct
import sys

MAGIC = 0x10
MAX_LEN = 18
WINDOW = 0x1000


def decompress(data):
    if not data or data[0] != MAGIC:
        raise ValueError("不是 LZ10：首字节 0x%02X" % (data[0] if data else -1))
    size = data[1] | (data[2] << 8) | (data[3] << 16)
    out = bytearray()
    i = 4
    while i < len(data) and (size == 0 or len(out) < size):
        flags = data[i]
        i += 1
        for bit in range(7, -1, -1):
            if i >= len(data):
                break
            if (flags >> bit) & 1:
                if i + 1 >= len(data):
                    break
                b1 = data[i]
                b2 = data[i + 1]
                i += 2
                length = (b1 >> 4) + 3
                disp = ((b1 & 0x0F) << 8) | b2
                start = len(out) - disp - 1
                if start < 0:
                    raise ValueError("回溯越界（数据损坏）")
                for k in range(length):
                    out.append(out[start + k])
            else:
                out.append(data[i])
                i += 1
            if size and len(out) >= size:
                break
    if size and len(out) != size:
        raise ValueError("解压长度不符：期望 %d，实际 %d" % (size, len(out)))
    return bytes(out)


def compress(src, max_chain=64):
    """贪心 + 3 字节哈希链。压缩率不是最优，但格式严格正确。"""
    n = len(src)
    out = bytearray([MAGIC, n & 0xFF, (n >> 8) & 0xFF, (n >> 16) & 0xFF])

    # 3 字节前缀 → 最近出现的位置（只留最后 max_chain 个）
    chains = {}
    i = 0
    pending = []
    flags = 0
    nbits = 0

    def flush():
        nonlocal pending, flags, nbits
        if nbits:
            # ★ 标志字节是**高位在前**：不足 8 个 token 时必须左移到高位，
            #   否则解码器从 bit7 开始读，会把整组的对应关系全错开一格。
            out.append((flags << (8 - nbits)) & 0xFF)
            out.extend(pending)
            pending = bytearray()
            flags = 0
            nbits = 0

    while i < n:
        best_len = 0
        best_disp = 0
        if i + 3 <= n:
            key = src[i:i + 3]
            cand = chains.get(key)
            if cand:
                for pos in reversed(cand[-max_chain:]):
                    disp = i - pos - 1
                    if disp < 0 or disp >= WINDOW:
                        continue
                    l = 3
                    limit = min(MAX_LEN, n - i)
                    while l < limit and src[pos + l] == src[i + l]:
                        l += 1
                    if l > best_len:
                        best_len = l
                        best_disp = disp
                        if l >= MAX_LEN:
                            break

        # 记录本位置（供后面引用）
        if i + 3 <= n:
            chains.setdefault(src[i:i + 3], []).append(i)

        flags <<= 1
        nbits += 1
        if best_len >= 3:
            flags |= 1
            pending.append(((best_len - 3) << 4) | (best_disp >> 8))
            pending.append(best_disp & 0xFF)
            # 把整个匹配区间的位置都登记，避免后续引用不到
            for j in range(i + 1, i + best_len):
                if j + 3 <= n:
                    chains.setdefault(src[j:j + 3], []).append(j)
            i += best_len
        else:
            pending.append(src[i])
            i += 1

        if nbits == 8:
            flush()
    flush()
    return bytes(out)


def _self_test():
    import random

    ok = True

    def bad(m):
        nonlocal ok
        ok = False
        print("   ✗ " + m)

    rng = random.Random(7)
    cases = {
        "空": b"",
        "短": b"AB",
        "全同": b"A" * 5000,
        "周期": (b"ABCD1234" * 900),
        "随机": bytes(rng.randrange(256) for _ in range(20000)),
        "混合": (b"hello world " * 500) + bytes(range(256)) * 20,
    }
    for name, src in cases.items():
        c = compress(src)
        d = decompress(c)
        if d != src:
            bad("%s：回原失败（%d → %d 字节）" % (name, len(src), len(d)))
        else:
            ratio = (100.0 * len(c) / len(src)) if src else 0
            print("   ✓ %-4s %7d → %7d 字节（%.0f%%）" % (name, len(src), len(c), ratio))

    # 交叉验证：bcmatools 的解码器（若临时目录还在）
    cross = r"C:\Users\Kevin\AppData\Local\Temp\bcmatools\LiquidFenrir-bcmatools-73f20f1"
    if os.path.isdir(cross):
        sys.path.insert(0, cross)
        try:
            from internal import lzss3_dec
            for name, src in cases.items():
                if not src:
                    continue
                via = bytes(lzss3_dec.decompress_bytes(compress(src)))
                if via != src:
                    bad("交叉验证失败（%s）：bcmatools 解出来不对" % name)
            print("   ✓ 交叉验证：bcmatools 解码器能解开我们压的每一份")
        except Exception as e:
            bad("交叉验证跑不起来：%s" % e)
    else:
        print("   · 跳过交叉验证（临时目录里没有 bcmatools）")

    print("自测 : %s" % ("通过" if ok else "失败"))
    return ok


if __name__ == "__main__":
    if "--self-test" in sys.argv:
        sys.exit(0 if _self_test() else 1)
    if len(sys.argv) == 3:
        src = open(sys.argv[1], "rb").read()
        open(sys.argv[2], "wb").write(compress(src))
        print("%d → %d 字节" % (len(src), os.path.getsize(sys.argv[2])))
    else:
        print(__doc__)
