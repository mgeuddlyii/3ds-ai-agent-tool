# 发布文案 · 定稿版（2026-12-06 · rev2）

> **rev2 变更**：删掉全部「离线攻略 / 本地模型 / 211 款游戏 / 1.18M 参数 / BM25」内容。
> 该功能未完成，**留作后续版本更新时再宣传**。改完后主卖点换成「AI 能请求、但不能执行」的审批模型。
> 连带影响：`r/LocalLLaMA` 那条线**暂缓**——它的整个切口就是「1.18M 参数塞进 256MB」，没有这个就没得讲。

目标版本 **v0.99.9**：https://github.com/mgeuddlyii/3ds-ai-agent-tool/releases/tag/v0.99.9

口径：**招测试的人**，不是发布作品。
不含任何帧率、延迟、性能数字 —— 没在真机上实测过。

---

## 发之前的三道关

| # | 关 | 状态 |
|---|---|---|
| 1 | 真机跑通：超 50 条消息后发送 / 发完立刻推摇杆 / 让 AI 提权到 L5 被拒 | ⬜ 未做 |
| 2 | 截图换成英文界面（现在 5 张全是中文） | ⬜ 未做 |
| 3 | GBAtemp 账号登录 | 🟡 进行中 |

---

## A. GBAtemp 首发（BB code，直接粘贴）

**版块**：Nintendo 3DS → 前缀选 **Homebrew app**
**地址**：https://gbatemp.net/forums/nintendo-3ds.199/post-thread

**标题：**

```
[Beta] 3DS AI Agent Tool — an AI agent on your console, with an approval gate (testers wanted)
```

**正文：**

```
Hi,

I've been building a homebrew app that puts an AI agent on a New 3DS. Everything
runs on the console — the HTTP client, the streaming parser, the tool-calling
loop, the software renderer. Plain C on devkitARM.

This is an early beta and I'm mainly looking for testers, not users yet.

[B]The part I'd point people at: the model can ask, but it can't do[/B]

The agent can request actions — write a file, list a folder, change a setting,
fetch a URL. None of them happen on their own. Every request lands on a
confirmation screen showing the real resolved path, and it waits for A.

Three things sit under that:

[LIST]
[*]actions come from a compile-time whitelist — the model can't invent one
[*]the model never supplies a path; the app resolves it
[*]a security level (L1–L5) decides what it's even allowed to ask for, and the
    model cannot raise its own level
[/LIST]

I built it this way because the alternative — an LLM with filesystem access on
your SD card — isn't something I'd install on my own console.

[B]Chat[/B]

Any OpenAI-compatible endpoint (DeepSeek, Zhipu, Kimi, Qwen, Doubao, ...).
Streaming, so text appears as it arrives instead of after a 20-second silence.
Each task keeps its own conversation history, so a few threads can run without
bleeding into each other.

[B]Voice[/B]

Hold ZL, speak, release. It transcribes and drops the text into the input box.

[Screenshots]

[B]Requirements[/B]

New 3DS / New 3DS XL / New 2DS XL. Luma3DS 13 or newer.

The original 3DS is out for two reasons: no ZL/ZR (voice and several shortcuts
are bound to them), and the renderer is pure software — 134 MHz vs 268 MHz is a
visible difference.

[B]You will need your own API key[/B]

Chat does not work out of the box. You need a key from a provider and you pay
that provider directly. There is no bundled key and there never will be — a
shared key inside a homebrew app gets abused and then dies.

[B]Install[/B]

.cia from Releases via FBI, or drop the .3dsx in /3ds/ and launch it from the
Homebrew Launcher. Settings, history and keys live in /3ds/aiconsole/.

[B]Uninstall[/B]

Delete /3ds/aiconsole/ and the title. Nothing is written outside that folder
unless you approve an action on the confirmation screen, and the app never
touches your saves or installed titles.

[B]What I need from testers[/B]

[LIST]
[*][B]Provider and model[/B] you tried, and whether streaming looked right
[*][B]Frame rate on real hardware[/B] — I only have emulator numbers so far
[*][B]Voice recognition[/B] with your accent, and in a noisy room
[*][B]The confirmation screen[/B] — did the path it showed match what you expected
[*][B]Crashes[/B] — what was on screen last
[/LIST]

Silent wrongness is the hardest thing to find alone, so if something looks off
but doesn't crash, still tell me.

[B]Known limitations[/B]

[LIST]
[*]software rendering; the UI isn't smooth yet
[*]the HTML viewer handles a subset only (no JS/CSS)
[*]config format may change between betas
[*]the English UI is complete, but a few corners are still Chinese-only
[*]stereoscopic 3D and the plugin backends are not done
[*][B]no offline mode yet[/B] — an on-device model for game guides is in progress
    but not in this build. Chat needs a network right now.
[/LIST]

MIT. Source and builds: https://github.com/mgeuddlyii/3ds-ai-agent-tool
```

---

## B. r/3dshacks（第二站，等拿到 3–5 条反馈再发）

标签 `Homebrew release`。低 karma 账号会被 automod 拦。48 小时内别发第二个帖。

**标题：**

```
[Homebrew release] An AI agent on New 3DS that can request actions but can't execute them (beta, testers wanted)
```

**正文：**

```
New 3DS / XL / 2DS XL only. No ZL/ZR on the old models, and the renderer is pure
software — 134 MHz vs 268 MHz is a visible difference.

What it is: a homebrew app that runs an AI agent on the console itself. Not a
remote control for something on your PC — the HTTP client, streaming parser,
tool-calling loop and renderer are all in the app, plain C.

The design decision I care about: the model can request actions, but it can't
execute them. It can ask to write a file, list a folder, change a setting, fetch
a URL. Every request lands on a confirmation screen showing the real resolved
path, and it waits for A.

Under that: actions come from a compile-time whitelist, the model never supplies
a path (the app resolves it), and a security level L1–L5 decides what it's even
allowed to ask for. The model can't raise its own level.

The alternative — an LLM with filesystem access on your SD card — isn't
something I'd install on my own console.

Chat is any OpenAI-compatible endpoint, streaming. Each task keeps its own
conversation history. Voice is hold ZL, speak, release.

Heads up before you download: you need your own API key (DeepSeek / Zhipu /
Kimi / Qwen / Doubao or any compatible endpoint) and you pay that provider. No
bundled key, ever.

It's an early beta. What I'd like to hear about:

- frame rate on real hardware (I only have emulator numbers)
- voice recognition with non-Chinese accents
- which provider and model you used, and whether streaming looked right
- whether the path on the confirmation screen matched what you expected
- crashes, and what was on screen

Known rough edges: software rendering isn't smooth, the HTML viewer is a subset,
the config format may change, a few UI corners are still Chinese-only, the
stereoscopic 3D and plugin backends aren't done, and there's no offline mode yet
(an on-device model is in progress, not in this build).

Uninstall is just deleting /3ds/aiconsole/ and the title.

MIT, source and builds: https://github.com/mgeuddlyii/3ds-ai-agent-tool
```

---

## C. 发帖操作清单

**GBAtemp：**
1. 登录 https://gbatemp.net/login/
2. 打开 https://gbatemp.net/forums/nintendo-3ds.199/post-thread
3. 前缀选 `Homebrew app`
4. 标题、正文照上面粘（BB code，别转 markdown）
5. 截图插在 `[Screenshots]` 那行
6. 记下帖子链接，以后每次发版回一帖顶上来

**Reddit：** 本机网络打不开 reddit.com，要发得先解决访问。

---

## D. 评论区必答题

**Q: Can it play games / download ROMs?**
> No. It has no ROM handling and no emulator. It's a chat client plus an action
> system that needs your approval for everything.

**Q: Does it work offline?**
> Not yet. An on-device model for game guides is in progress, but it isn't in
> this build. Right now chat needs a network and a key.

**Q: Why does it need an API key? Can't the AI run on the console?**
> A conversational model doesn't fit in 256 MB. What runs on the console is the
> whole client — TLS, streaming, tool-call parsing, rendering. The model itself
> is hosted. An on-device model is planned for a later version, for a narrower
> job.

**Q: Isn't this just ChatGPT in a browser?**
> A 3DS browser can't hold a session, can't stream, and can't do tool calls. The
> entire client is in the app.

**Q: Is this safe?**
> The model can request actions but can't execute them. Every one lands on a
> confirmation screen with the real resolved path. The whitelist is compile-time
> and the model never supplies a path.

**Q: Old 3DS support?**
> Not planned. No ZL/ZR, and 134 MHz with a software renderer isn't a good
> experience.
