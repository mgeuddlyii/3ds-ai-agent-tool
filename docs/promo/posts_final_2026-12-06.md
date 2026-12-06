# 发布文案 · 定稿版（2026-12-06 · rev3）

> **rev3 变更**：全文改写去 AI 味。删掉破折号堆叠、三段式并列、"The part I'd
> point people at"、"Three things sit under that"、"silent wrongness" 这类
> 只有模型会写的结构。改成短句、口语连接词、不整齐的分段。
> rev2 变更：撤掉全部离线攻略 / 本地模型内容（该功能未完成，留作后续版本）。

目标版本 **v0.99.9**：https://github.com/mgeuddlyii/3ds-ai-agent-tool/releases/tag/v0.99.9

---

## 发之前的三道关

| # | 关 | 状态 |
|---|---|---|
| 1 | 真机跑通：超 50 条消息后发送 / 发完立刻推摇杆 / 让 AI 提权到 L5 被拒 | ⬜ 未做 |
| 2 | 截图换成英文界面（现在 5 张全是中文） | ⬜ 未做 |
| 3 | GBAtemp 审核放行 | 🟡 排队中 |

---

## A. GBAtemp（BB code，直接粘贴）

**版块**：Nintendo 3DS
**地址**：https://gbatemp.net/forums/nintendo-3ds.199/post-thread
**已发**：https://gbatemp.net/threads/beta-3ds-ai-agent-tool-an-ai-agent-on-your-console-with-an-approval-gate-testers-wanted.687302/

**标题：**

```
[Beta] 3DS AI Agent Tool - an AI agent on the 3DS, looking for testers
```

**正文：**

```
Hi,

I made a homebrew app that runs an AI agent on a New 3DS. Everything is on the
console: TLS, SSE parsing, the tool call loop, the software renderer. Plain C,
devkitARM.

It's an early beta. I'm after testers, not users. Some things aren't done yet,
list at the bottom.

What I actually care about here is the action system.

The model can ask to do things. Write a file, list a folder, change a setting,
fetch a URL. It can't do any of it by itself. Every request stops on a
confirmation screen that shows the real path, and waits for A.

Actions come from a compile-time whitelist, so it can't make one up. The model
never gives a path either, the app resolves it. And there's a security level
(L1-L5) for what it's even allowed to ask for. It can't raise its own level.

Reason is simple. An LLM with filesystem access to my SD card is not something
I want to install.

Chat

Any OpenAI-compatible endpoint. DeepSeek, Zhipu, Kimi, Qwen, Doubao, whatever.
Streaming, so you see text as it comes instead of staring at a blank screen.
Each task keeps its own history.

Voice

Hold ZL, talk, let go. It transcribes into the input box.

What you need

New 3DS / New 3DS XL / New 2DS XL. Luma 13+.

Old 3DS is out. No ZL/ZR, and the renderer is software, so 134MHz is going to be
painful.

You need your own API key. Chat doesn't work without one. Pick a provider, pay
them, paste the key. There's no key bundled in the app and there won't be,
someone always ruins a shared key.

Install: grab the .cia and use FBI, or drop the .3dsx in /3ds/ and open it from
the Homebrew Launcher. Everything lives in /3ds/aiconsole/.

Uninstall: delete that folder and the title. It doesn't write anywhere else
unless you approve an action, and it doesn't touch saves or installed titles.

If you test it, I'd like to know:

- which provider and model, and if streaming looked right
- frame rate on real hardware, I only have emulator numbers
- voice, especially if English isn't your first language or the room is noisy
- on the confirmation screen, did the path match what you expected
- crashes, and what was on screen

If something looks wrong but doesn't crash, still tell me. That kind of thing is
impossible to find alone.

Not done yet:

- software rendering, UI is not smooth
- HTML viewer only does a subset, no JS/CSS
- config format might change
- English UI is complete but a few corners are still Chinese
- stereoscopic 3D and the plugin backends
- no offline mode. there's an on-device model in progress but it's not in this
  build, so chat needs network right now

MIT. https://github.com/mgeuddlyii/3ds-ai-agent-tool
```

---

## B. r/3dshacks（第二站，等拿到 3–5 条反馈再发）

标签 `Homebrew release`。低 karma 账号会被 automod 拦。48 小时内别发第二个帖。

**标题：**

```
[Homebrew release] AI agent on New 3DS - it can ask to do things, but it can't do them (beta, testers wanted)
```

**正文：**

```
New 3DS / XL / 2DS XL only. Old models have no ZL/ZR and the renderer is
software, 134MHz is rough.

What it is: an AI agent that runs on the console. Not a remote for something on
your PC. TLS, SSE streaming, the tool call parser, the renderer, all in the app.
Plain C.

The bit I care about is the action system.

The model can ask to write a file, list a folder, change a setting, fetch a URL.
It can't do any of it alone. Every request stops on a confirmation screen with
the real path on it, and waits for A.

Actions come from a compile-time whitelist. The model never supplies a path, the
app resolves it. There's a security level (L1-L5) for what it's allowed to ask
for, and it can't raise its own level.

An LLM with filesystem access to my SD card is not something I want installed.

Chat is any OpenAI-compatible endpoint, streaming. Each task has its own
history. Voice is hold ZL, talk, let go.

Before you download: you need your own API key. DeepSeek, Zhipu, Kimi, Qwen,
Doubao, whatever. You pay them, not me. No key is bundled and there won't be
one.

Early beta. Things I'd like to hear:

- frame rate on real hardware, I only have emulator numbers
- voice, especially non-Chinese accents or a noisy room
- which provider and model, and if streaming looked right
- on the confirmation screen, did the path match what you expected
- crashes, and what was on screen

If something looks off but doesn't crash, still tell me.

Rough edges: UI isn't smooth, HTML viewer is a subset, config format may change,
some UI corners are still Chinese only, 3D and plugin backends aren't done, no
offline mode yet (on-device model is in progress, not in this build).

Uninstall: delete /3ds/aiconsole/ and the title.

MIT, source and builds: https://github.com/mgeuddlyii/3ds-ai-agent-tool
```

---

## C. 发帖操作清单

**GBAtemp：**
1. 登录 https://gbatemp.net/login/
2. 打开 https://gbatemp.net/forums/nintendo-3ds.199/post-thread
3. 编辑器点 `[ ]` 切到 BB code 模式，再粘正文
4. 截图等英文图做好再加

**Reddit：** 本机网络打不开 reddit.com，要发得先解决访问。

---

## D. 评论区必答题

**Q: Can it play games / download ROMs?**
> No. No ROM handling, no emulator. It's a chat client plus an action system
> that needs your approval for everything.

**Q: Does it work offline?**
> Not yet. On-device model is in progress, not in this build. Chat needs network
> and a key right now.

**Q: Why does it need an API key? Can't the AI run on the console?**
> A conversational model doesn't fit in 256MB. What runs on the console is the
> client. The model itself is hosted. An on-device model is planned later, for a
> narrower job.

**Q: Isn't this just ChatGPT in a browser?**
> A 3DS browser can't hold a session, can't stream, can't do tool calls. The
> whole client is in the app.

**Q: Is this safe?**
> It can ask, it can't execute. Everything stops on a confirmation screen with
> the real path. Whitelist is compile-time, paths never come from the model.

**Q: Old 3DS support?**
> Not planned. No ZL/ZR, and 134MHz with a software renderer isn't fun.
