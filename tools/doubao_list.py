#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
doubao_list.py —— 用当前 session 拉"最近会话列表"，判断某次请求有没有真的建出对话。

── 为什么需要它（2026-11-14）──
用户反馈：平时在插件/PC 上发请求，手机豆包 App 里能看到那轮对话；
但这次**上传图片**的请求，手机上什么都没出现。
如果请求真的成功建了一轮对话，历史里就该有它；看不到 = 那次请求
**没有产生真正的对话**（很可能是附件被丢弃后回的模板应答）。

所以判据不是"HTTP 200"，而是"历史里有没有这一轮"。

用法：python tools/doubao_list.py [关键词]
"""

import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import doubao_imgprobe as P


def get_web_id(cookie):
    st, raw = P.http(P.BASE + "/chat/", "GET", None,
                     {"user-agent": P.UA, "cookie": cookie}, False)
    m = re.search(r'["\']web_id["\']\s*[:=]\s*["\'](\d{10,25})["\']',
                  raw.decode("utf-8", "replace"))
    return m.group(1) if m else "0"


def main():
    kw = sys.argv[1] if len(sys.argv) > 1 else ""
    if not os.path.exists(P.SESSION):
        print("!! 没有 session，先跑 tools/qr_now.py --loop")
        return 1
    sess = json.load(open(P.SESSION, encoding="utf-8"))
    cookie = sess["cookie_header"]

    web_id = get_web_id(cookie)
    print("web_id=%s" % web_id)

    q = "&".join([
        "aid=497858", "device_id=" + web_id, "device_platform=web",
        "language=zh", "pc_version=3.17.3", "pkg_type=release_version",
        "real_aid=497858", "region=CN", "samantha_web=1", "sys_region=CN",
        "tea_uuid=" + web_id, "use-olympus-account=1", "version_code=20800",
    ])
    url = P.BASE + "/samantha/conversation/list?" + q + "&web_id=" + web_id
    # ★ 必须 POST 且带这套头（照 shared/doubao.c 的 db_verify_login）：
    #   content-type / agw-js-conv: str / Referer / Origin / x-flow-trace
    #   少一个就被网关判成"非预期客户端"，GET 直接 404。
    import uuid
    hdr = {"origin": P.BASE, "referer": P.BASE + "/chat/",
           "user-agent": P.UA, "cookie": cookie,
           "content-type": "application/json",
           "agw-js-conv": "str",
           "x-flow-trace": json.dumps({"trace_id": uuid.uuid4().hex,
                                       "span_id": uuid.uuid4().hex})}

    st, raw = P.http(url, "POST",
                     json.dumps({"cursor": 0, "count": 20}).encode(), hdr, False)
    txt = raw.decode("utf-8", "replace")
    print("HTTP=%s  %d bytes" % (st, len(txt)))
    if st != 200:
        print(txt[:300])
        return 1

    d = json.loads(txt)
    if d.get("code") != 0:
        print("code=%s  %s" % (d.get("code"), txt[:300]))
        return 1

    convs = (d.get("data") or {}).get("conversation_list") or \
            (d.get("data") or {}).get("conversations") or []
    if not convs:
        # 结构可能变了，原样打一段，方便照着眼看
        print("没解析出列表，原始片段：")
        print(txt[:600])
        return 0

    print("\n最近 %d 个会话：" % len(convs))
    hit = False
    for c in convs[:15]:
        title = (c.get("title") or c.get("conversation_name") or
                 c.get("name") or "")
        cid = c.get("conversation_id") or c.get("id") or ""
        t = c.get("create_time") or c.get("update_time") or ""
        mark = ""
        if kw and kw in title:
            mark = "   <== 命中"
            hit = True
        print("  %-30s %-22s %s%s" % (title[:30], str(cid)[:22], t, mark))

    if kw:
        print("\n关键词「%s」%s" % (kw, "在列表里" if hit else "**不在**列表里"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
