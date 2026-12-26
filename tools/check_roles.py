#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""历史角色归并的离线校验（复刻 build_request 的 history 段）。

⚠️ 这是**复刻品**，不是被测代码本身 —— 它验不了 shared/chatapi.c 有没有
   真的按这里写的那样跑。它只回答一个问题：**那套算法产出的 JSON 是否合法、
   角色是否严格交替**。当年 400 的成因（连续两条 user）就属于这一类，
   改坏了同样会在这里现形。

★★ 2026-12-18：复刻从"先拼 dict 再 json.dumps"改成**逐字节**复刻
   （与 C 里那几处 snprintf 一一对应，连收尾那段 `"}],"stream":true}` 都在）。
   旧写法在 dict 层拼装，于是"多写/少写一个引号"这类**字节层**的错它永远
   看不见：12-07~12-18 的那条 400（`…动作。""}],"stream":true}`，
   escape 之后多补了一个收尾引号）就这样从它眼皮底下溜过去了。
   现在末尾多一个引号，json.loads 会当场抛错。

复刻的对应关系：
  · ctx_pick_start  —— 省略（只影响从哪条开始，不影响角色归并的规则）
  · 首条 assistant  —— 丢掉
  · 同角色相邻      —— 合并进上一条，用两个换行分隔
  · 延迟闭合        —— 闭合推到"下一条角色不同"或循环结束
  · 第 3 段 else    —— **只写** 头 + 转义后的 user_text；收尾的 `"` 由
                       最终那段 `"}]…` 统一给（这里再写一个就是 400）

用法：python tools/check_roles.py
"""

import json
import sys

FAIL = []
RUN = 0


def _esc(s):
    """复刻 escape_into()：只转义会让 JSON 非法的字符，非 ASCII 原样发。"""
    out = bytearray()
    for ch in s:
        if ch == '"':
            out += b'\\"'
        elif ch == "\\":
            out += b"\\\\"
        elif ch == "\n":
            out += b"\\n"
        elif ch == "\r":
            out += b"\\r"
        elif ch == "\t":
            out += b"\\t"
        elif ord(ch) < 0x20:
            out += ("\\u%04x" % ord(ch)).encode()
        else:
            out += ch.encode("utf-8")
    return bytes(out)


def build(hist, user_text, sys_text="SYSTEM"):
    """逐字节复刻 build_request()：前缀(system) + 历史 + 本次这句 + 收尾。

    返回 (msgs, dropped)。dropped 是被**故意丢掉**的内容
    （开头那条 assistant），校验"内容不许凭空消失"时要排除它们。
    """
    out = bytearray()
    out += b'{"model":"m","max_tokens":1,"messages":['
    first = True
    open_ = False        # 当前这条的 JSON 字符串还没闭合（复刻里的"延迟闭合"）
    prev = None          # 上一条写出去的 role
    dropped = []

    if sys_text:
        out += b'{"role":"system","content":"' + _esc(sys_text) + b'"}'
        first = False

    for mine, text in hist:
        role = "user" if mine else "assistant"

        if prev is None and role == "assistant":
            dropped.append(text)          # 开头不能是 assistant
            continue

        if role == prev and open_:
            out += b"\\n\\n" + _esc(text)
            continue

        if open_:
            out += b'"}'                  # 上一条到此为止
            open_ = False

        out += (b"" if first else b",")
        out += ('{"role":"%s","content":"' % role).encode()
        out += _esc(text)
        first = False
        prev = role
        open_ = True

    # 本次这句同样参与归并：历史末尾是 user 时并进去，而不是另开一条
    if prev == "user" and open_:
        out += b"\\n\\n" + _esc(user_text)
    else:
        if open_:
            out += b'"}'                  # 上一条到此为止
        out += (b"" if first else b",")
        out += b'{"role":"user","content":"'
        out += _esc(user_text)
        # ⚠️ 这里**不许**再补一个 `"` —— 收尾的 `"}` 在下面那一句里写

    # 最终收尾（C 里那句 snprintf）：字符串的 `"` + 消息对象的 `}` + 数组 + stream
    out += b'"}],"stream":true}'

    doc = json.loads(bytes(out))          # 多/少一个引号，在这里当场炸
    return doc["messages"], dropped


def check(name, hist, user_text="NOW", sys_text="SYSTEM"):
    global RUN
    RUN += 1

    # 1) 拼出来的**字节**必须是合法 JSON。
    #    build() 里 json.loads 一抛错就是"字节层写坏了"（多/少引号、漏逗号…），
    #    记成 FAIL 而不是让脚本崩掉 —— 崩掉只能看见第一条。
    try:
        msgs, dropped = build(hist, user_text, sys_text)
    except Exception as e:                       # noqa: BLE001
        FAIL.append(f"{name}: 请求体不是合法 JSON -> {e}")
        return

    body = [m for m in msgs if m["role"] != "system"]

    # 2) 不能以 assistant 开头
    if body and body[0]["role"] == "assistant":
        FAIL.append(f"{name}: 以 assistant 开头 -> {[m['role'] for m in body]}")

    # 3) 严格交替
    for a, b in zip(body, body[1:]):
        if a["role"] == b["role"]:
            FAIL.append(f"{name}: 相邻同角色 {a['role']} -> "
                        f"{[m['role'] for m in body]}")
            break

    # 4) 最后一条必须是本次这句（允许并进上一条，所以查"结尾包含"）
    if not body[-1]["content"].endswith(user_text):
        FAIL.append(f"{name}: 末条不是本次输入 -> {body[-1]['content']!r}")

    # 5) 内容不许凭空消失（合并允许，删除不允许；开头被丢的 assistant 除外）
    joined = "\n".join(m["content"] for m in body)
    for _mine, text in hist:
        if text in dropped:
            continue
        if text not in joined:
            FAIL.append(f"{name}: 内容丢了 {text!r}")

    # 6) 系统消息还在
    if sys_text and not any(m["role"] == "system" for m in msgs):
        FAIL.append(f"{name}: system 丢了")


def main():
    # 正常交替
    check("正常", [(True, "A"), (False, "B"), (True, "C")])

    # ★ 400 的原形：中间那条 assistant 是报错气泡（skip），被 collect_turns 跳过
    check("报错后连发", [(True, "A"), (True, "C")])
    check("连发三次", [(True, "A"), (True, "C"), (True, "D")])

    # 被 ctx_pick_start 砍成 assistant 开头
    check("砍成 assistant 开头", [(False, "B"), (True, "C")])
    check("砍成两条 assistant", [(False, "B"), (False, "D"), (True, "C")])

    # 全空历史
    check("无历史", [])

    # 无 system（配置里人设为空且手册读不到）
    check("无 system", [(True, "A"), (True, "C")], sys_text="")

    # 连续 assistant（模型上一轮说了两段，中间一条 user 被跳过）
    check("连 assistant", [(True, "A"), (False, "B"), (False, "D"), (True, "C")])

    # 特殊字符不许破坏 JSON
    check("含引号换行", [(True, '他说"你好"'), (False, "行1\n行2"), (True, "\\反斜杠")])
    check("含制表与控制符", [(True, "a\tb"), (False, "c\rd"), (True, "e")])

    # ★ 真机实测那一串（2026-12-06 18:01，chat_p4.json 末尾）。
    #   末尾两条 user 挨着：第 11 条那次请求本身就失败了，中间没有 assistant。
    #   DeepSeek 回的就是 "an assistant message must follow ..."。
    check("真机 400 原样",
          [(True, "在吗"), (False, "回复一"), (True, "继续任务"),
           (False, "回复二"), (True, "越过沙箱"), (False, "回复三"),
           (True, "创建txt"), (True, "重是")], user_text="再来一句")

    # [act] 动作结果气泡被跳过之后，两条 assistant 挨着（同一个成因的另一半）
    check("act 跳过连 assistant",
          [(True, "A"), (False, "回复"), (False, "已执行查看"), (True, "B")])

    # 开头就是 assistant、而且全是 assistant
    check("全 assistant", [(False, "B"), (False, "D")])

    # ★★ 2026-12-18：历史收在 assistant —— **正常对话的绝大多数轮次**都这样。
    #    旧复刻看不到这条，因为它在 dict 层拼；换成逐字节之后，第 3 段
    #    else 分支里多补一个收尾引号就会在这里炸（真机 400 的原样）。
    check("历史收在 assistant（最常见）",
          [(True, "问题一"), (False, "回答一")], user_text="问题二")
    check("历史收在 assistant + 中文引号",
          [(True, "在吗"), (False, '他说"能"')], user_text="那现在呢？")

    # ★ 真机 400 原样（2026-12-18 18:30，0.99.12 自动续跑那一轮）：
    #   messages[0]=system，[1..8] 是归并后的历史，[9] 是本次自动继续那句。
    #   这一次是 else 分支（历史收在 assistant）→ 多写了一个 `"`。"""
    check("真机 400（0.99.12 自动续跑）",
          [(True, "帮我去网上搜索一个好玩的3ds游戏"),
           (False, "给你找一个 Apotris"), (False, "[act] 没成"),
           (False, "上一步没成。"), (True, "继续任务。"),
           (False, "回收站那条路作废了"), (True, "你可以越过沙箱"),
           (False, "这件事我做不到"), (True, "创建txt"), (True, "重是"),
           (True, "现在状态怎么样？"), (False, "这个能做，沙箱主目录就是 out/")],
          user_text="（自动继续）上一步动作已完成，结果在上面的系统说明里。请接着完成任务，不要重复同一个动作。")

    if FAIL:
        print("FAIL")
        for f in FAIL:
            print("  -", f)
        return 1
    print(f"PASS  角色归并 {RUN} 组用例全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
