#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""从 .cia 里抽出指定 content，并解密成明文 NCCH。

============================ 为什么要解密 ============================
.cia 里的 content **不是** NCCH 格式的加密（keyY=NCCH 签名前 16 字节），
而是 CDN 下载格式：用 ticket 里的 title key 做 AES-128-**CBC**。
  title key : AES-128-CBC(key=common key, IV=titleID_BE || 0*8) 解 ticket+0x7F
  content   : AES-128-CBC(key=title key, IV=content_index(u16 BE) || 0*14)
这个在 3dbrew/Ticket 里写得很明确（"decrypt content downloaded from the CDN
using 128-bit AES-CBC with the content index as the IV"）。

homebrew（NoCrypto，ncchflag[7] & 0x4）的 content 是明文，直接抽。
判据不靠猜：解完必须能读到 "NCCH" magic，读不到就报错。

============================ 自检 ============================
抽出来的 content 大小必须等于 TMD 里记的 size；解完 magic 必须是 NCCH。
"""
import os
import struct
import sys

CIA_HDR = 0x2020
COMMON_KEY = bytes.fromhex("CEE7D8AB30AF1C854B8BE0D06E2AAC2C")

SIG_LEN = {0x00010000: 0x200, 0x00010001: 0x100, 0x00010002: 0x3C,
           0x00010003: 0x200, 0x00010004: 0x100, 0x00010005: 0x3C}


def align(v, a):
    return (v + a - 1) // a * a


def be16(b, o):
    return struct.unpack_from(">H", b, o)[0]


def aes_cbc_decrypt(key, iv, data):
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    d = Cipher(algorithms.AES(key), modes.CBC(iv)).decryptor()
    return d.update(data) + d.finalize()


def parse_cia(path):
    """返回 CIA 布局 + 各 content 元信息（偏移相对 content data 起点）。"""
    fsz = os.path.getsize(path)
    with open(path, "rb") as f:
        h = f.read(CIA_HDR)
        if le32(h, 0) != CIA_HDR:
            raise RuntimeError("不是 CIA（header_size=0x%X）" % le32(h, 0))
        cert_size = le32(h, 0x08)
        tik_size = le32(h, 0x0C)
        tmd_size = le32(h, 0x10)
        meta_size = le32(h, 0x14)
        content_size = struct.unpack_from("<Q", h, 0x18)[0]

        tik_off = align(CIA_HDR + cert_size, 0x40)
        tmd_off = align(tik_off + tik_size, 0x40)

        f.seek(tik_off)
        ticket = f.read(tik_size)
        f.seek(tmd_off)
        tmd = f.read(tmd_size)

        sig_type = struct.unpack_from(">I", tmd, 0)[0]
        if sig_type not in SIG_LEN:
            raise RuntimeError("未知 TMD 签名类型 0x%08X" % sig_type)
        body = align(4 + SIG_LEN[sig_type], 0x40) + 0x40
        title_id = struct.unpack_from(">Q", tmd, body + 0x0C)[0]
        title_ver = be16(tmd, body + 0x5C)
        n = be16(tmd, body + 0x5E)
        rec_off = len(tmd) - n * 0x30
        std = body + 0x964
        if rec_off < body + 0x64 or not (0 <= rec_off - std <= 0x40):
            raise RuntimeError("content records 布局异常（0x%X vs 0x%X）"
                               % (rec_off, std))
        contents = []
        acc = 0
        for i in range(n):
            o = rec_off + i * 0x30
            csz = struct.unpack_from(">Q", tmd, o + 0x08)[0]
            contents.append({
                "id": struct.unpack_from(">I", tmd, o)[0],
                "index": be16(tmd, o + 0x04),
                "type": be16(tmd, o + 0x06),
                "size": csz,
                "sha256": tmd[o + 0x10:o + 0x30],
                "ncoff": acc,
            })
            acc += csz
        data_off = align(tmd_off + tmd_size, 0x40)
        if data_off + acc + meta_size != fsz:
            raise RuntimeError("大小核对失败：%d != %d"
                               % (data_off + acc + meta_size, fsz))
        if acc != content_size:
            raise RuntimeError("content 总长不符 %d != %d" % (acc, content_size))

        # ticket 里的加密 title key
        tsig = struct.unpack_from(">I", ticket, 0)[0]
        if tsig not in SIG_LEN:
            raise RuntimeError("未知 ticket 签名类型 0x%08X" % tsig)
        tdata = align(4 + SIG_LEN[tsig], 0x40)
        enc_key = ticket[tdata + 0x7F:tdata + 0x8F]
        tik_title_id = struct.unpack_from(">Q", ticket, tdata + 0x9C)[0]
        if tik_title_id != title_id:
            raise RuntimeError("ticket titleID 0x%016X != TMD 0x%016X"
                               % (tik_title_id, title_id))
        keyy_idx = ticket[tdata + 0xB1]

    return {"path": path, "fsz": fsz, "title_id": title_id,
            "title_ver": title_ver, "contents": contents,
            "data_off": data_off, "enc_title_key": enc_key,
            "keyy_idx": keyy_idx}


def size_of(tmd, o):
    return struct.unpack_from(">Q", tmd, o + 0x08)[0]


def le32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def decrypt_title_key(info, common_key=COMMON_KEY):
    iv = struct.pack(">Q", info["title_id"]) + b"\x00" * 8
    return aes_cbc_decrypt(common_key, iv, info["enc_title_key"])


def extract(info, index, out_path, common_key=COMMON_KEY):
    c = [x for x in info["contents"] if x["index"] == index]
    if not c:
        raise RuntimeError("没有 index=%d 的 content（有：%s）"
                           % (index, [x["index"] for x in info["contents"]]))
    c = c[0]
    with open(info["path"], "rb") as f:
        f.seek(info["data_off"] + c["ncoff"])
        raw = f.read(c["size"])
    if len(raw) != c["size"]:
        raise RuntimeError("读不全：%d / %d" % (len(raw), c["size"]))

    # ⚠️ CIA 里的 content 是**整段**用 title key 加密的（连 0x100 的 magic 也是密文），
    # 所以不能靠 raw[0x18F] 判 NoCrypto —— 那个字节本身就是密文。
    # 正确顺序：raw 已经是 NCCH 明文就直接用（部分打包工具不加密），否则解密。
    if raw[0x100:0x104] == b"NCCH":
        out = raw
        how = "明文（CIA 未加密 content）"
    else:
        tk = decrypt_title_key(info, common_key)
        iv = struct.pack(">H", index) + b"\x00" * 14
        out = aes_cbc_decrypt(tk, iv, raw)
        how = "AES-CBC（titlekey %s）" % tk.hex()

    if out[0x100:0x104] != b"NCCH":
        raise RuntimeError("解密后 magic=%r，不是 NCCH —— key 或算法不对"
                           % out[0x100:0x104])
    if out_path:
        with open(out_path, "wb") as f:
            f.write(out)
    ct = out[0x18D] >> 2
    ft = out[0x18D] & 3
    romfs_off = le32(out, 0x1B0) * 0x200
    romfs_size = le32(out, 0x1B4) * 0x200
    print("  content #%d  %d 字节  %s" % (index, len(out), how))
    print("  NCCH: content_type=%d form_type=%d romfs_off=0x%X romfs_size=0x%X"
          % (ct, ft, romfs_off, romfs_size))
    return out


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) < 3:
        print("用法: extract_cia.py <cia> <content_index> <out.app>")
        print("      extract_cia.py --list <cia>")
        sys.exit(2)
    if a[0] == "--list":
        info = parse_cia(a[1])
        print("TitleID 0x%016X v%d" % (info["title_id"], info["title_ver"]))
        for c in info["contents"]:
            print("  #%d type=0x%04X %d 字节" % (c["index"], c["type"],
                                              c["size"]))
        sys.exit(0)
    info = parse_cia(a[0])
    print("TitleID 0x%016X  keyY索引=%d" % (info["title_id"], info["keyy_idx"]))
    extract(info, int(a[1]), a[2])
