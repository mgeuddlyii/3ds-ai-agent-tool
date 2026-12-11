#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""把验收截图拼成帖子用的动图（GIF）。

不新拍任何截图 —— 素材全是 tools/out/shots/ 下已有的验收产物，
所以这一步基本不消耗机时。

三张：
  1) chat.gif      对话流式打字 -> 表格 / 代码块长出来   （最能打的那张）
  2) ime.gif       下屏拼音键盘按键 -> 上屏出字
  3) confirm.gif   动作请求弹出确认屏 -> 焦点移到「允许」

版式统一做成"掌机"：外框 + 上屏 400x240 + 缝 + 下屏 320x240 居中。
两屏拼在一起，看的人一眼知道这是 3DS 而不是某个网页。
"""
import os
import sys

from PIL import Image

SHOTS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "shots")
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "gif")

PAD = 12          # 外框
SEAM = 8          # 两屏之间的缝
TOP_W, TOP_H = 400, 240
BOT_W, BOT_H = 320, 240
BG = (24, 27, 31)

CAN_W = TOP_W + PAD * 2
CAN_H = PAD * 2 + TOP_H + SEAM + BOT_H


def load(name, side):
    p = os.path.join(SHOTS, "%s_%s.png" % (name, side))
    if not os.path.exists(p):
        raise SystemExit("缺图: %s" % p)
    return Image.open(p).convert("RGB")


def compose(top_name, bot_name):
    """上屏贴顶、下屏居中，外面套一圈深色框。"""
    cv = Image.new("RGB", (CAN_W, CAN_H), BG)
    if top_name:
        cv.paste(load(top_name, "top"), (PAD, PAD))
    if bot_name:
        cv.paste(load(bot_name, "bottom"),
                 (PAD + (TOP_W - BOT_W) // 2, PAD + TOP_H + SEAM))
    return cv


def save_gif(frames, path, durations, colors=128):
    """量化到同一个调色板再存，避免逐帧换色导致闪烁。"""
    q = [f.quantize(colors=colors, method=Image.MEDIANCUT,
                    dither=Image.NONE) for f in frames]
    q[0].save(path, save_all=True, append_images=q[1:],
              duration=durations, loop=0, optimize=True, disposal=1)
    kb = os.path.getsize(path) / 1024.0
    print("  %-14s %2d 帧  %6.1f KB" % (os.path.basename(path), len(frames), kb))


def build_chat():
    """第一轮流式：从空对话打到表格 + 代码块，最后停在成品。"""
    seq = [
        ("M_1_chat_ready", "M_1_chat_ready", 900),
        ("M_2_chat_qp",    "M_2_chat_qp",    700),
        ("M_stream_1",     "M_stream_1",     450),
        ("M_stream_1_2",   "M_stream_1_2",   420),
        ("M_stream_1_3",   "M_stream_1_3",   420),
        ("M_stream_1_4",   "M_stream_1_4",   900),
        ("M_4_final",      "M_4_final",     2600),
    ]
    frames = [compose(t, b) for t, b, _ in seq]
    save_gif(frames, os.path.join(OUT, "chat.gif"), [d for _, _, d in seq])


def build_ime():
    """键盘：打开 -> 打 ni -> 上屏 -> 空格 -> 收起。"""
    seq = [
        ("IM_1_keyboard",     "IM_1_keyboard",     800),
        ("IM_2_ime_open",     "IM_2_ime_open",     600),
        ("IM_3_pinyin_ni",    "IM_3_pinyin_ni",   1400),   # 按键高亮就在这一帧
        ("IM_4_committed",    "IM_4_committed",    700),
        ("IM_5_space",        "IM_5_space",        500),
        ("IM_6_after",        "IM_6_after",       1800),
    ]
    frames = [compose(t, b) for t, b, _ in seq]
    save_gif(frames, os.path.join(OUT, "ime.gif"), [d for _, _, d in seq])


def build_confirm():
    """动作门：AI 要写文件 -> 上屏列出全文 + 下屏确认屏 -> 执行完。

    ⚠️ 不要 O_5_focus_allow：12-04 把确认屏的默认焦点改成「允许」之后，
    那一帧拍出来和 O_4_confirm 一模一样（脚本里那步 RIGHT 也删了），
    放进去只会让动图卡两下。
    """
    seq = [
        ("O_1_chat",           "O_1_chat",           700),
        ("O_2_phrase_filled",  "O_2_phrase_filled",  600),
        ("O_3_replied",        "O_3_replied",        900),
        ("O_4_confirm",        "O_4_confirm",       2000),   # 确认屏：允许/拒绝
        ("O_6_after_allow",    "O_6_after_allow",   2500),   # 执行完 —— 收尾用这一帧
        # ⚠️ 不用 O_7_back_to_chat 收尾：那一帧顶屏最上面两行字叠印在一起
        #    （滚回顶部时 badge 与首段撞位），发帖用的图里不能带明显瑕疵。
        #    叠印本身已记为待复核，等下一轮一起修，不在这轮展开。
    ]
    frames = [compose(t, b) for t, b, _ in seq]
    save_gif(frames, os.path.join(OUT, "confirm.gif"), [d for _, _, d in seq])


def main():
    if not os.path.isdir(OUT):
        os.makedirs(OUT)
    print("画布 %dx%d" % (CAN_W, CAN_H))
    build_chat()
    build_ime()
    build_confirm()


if __name__ == "__main__":
    main()
