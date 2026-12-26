# 3ds-ai 跨会话待办清单

> 存在意义：**TaskCreate 的任务列表按会话隔离**，新开一个会话就查不到了
> （存储落在 `C:\Users\Kevin\.workbuddy\tasks\<session-id>\1.json…N.json`）。
> 这个文件和每日记忆才是真正跨会话的。接手先看这里。
>
> 状态口径：**已完成 = 代码/产物里能验证到**，不是"日志里写过"。
>
> ⚠️ 跑任何验收趟之前先确认：`user/sdmc/3ds/AIConsole.3dsx` 的 magic 是 `3DSX,`、
> 大小和 `app/AIConsole.3dsx` 一致。E 趟（更新链路）会用它自己的假包把你这张真主程序
> 顶成 1320 字节的 `FAKE-3DSX-PAYLOAD-FOR-ACCEPTANCE` —— 跑完记得 `restore_main_3dsx()`
> 会兜底（已加），但兜底前提是你之前 build 过。

---

## 2026-12-27：0.99.22（真机实测报的 4 个 bug）

| # | 现象 | 状态 |
|---|---|---|
| 1 | 「更多」里的「从电脑取文件」没做却留着入口 | ✅ 已删菜单项（`sc_more.c` MORE_N 7→6；SCREEN_XFER 屏代码保留不动，同删「工作台/内容更新」的做法） |
| 2 | 插件页顶屏蓝色标题条缺一块（只铺 320/400） | ✅ `sc_plugins.c render_top()` 误用 `w_bot_header`（320 宽）→ 改 `w_top_header(..., NULL)`；`sc_dock.c` / `sc_more.c` 顶屏同款误用一并修 |
| 3 | 主界面十字键选不到顶上「设置」 | ✅ 加进焦点环 `SLOT_SETTING`（环：开始对话→配置 API→更多→设置；RIGHT×2 仍到「更多」，回归脚本依赖） |
| 4 | 思考时思考文本「飞起来」+ 1023 字后不生成 | ✅ 0.99.23：① `CHAT_THINK_MAX` 1024→8192（思考缓冲顶在 1023 字节）；② 流式正文 `g_live_len+n < REPLY_CHUNK+1`(1024) → `CHAT_AITXT`（**流式正文超 1023 字节后增量全丢=真·无法继续**）；③ think_display 改尾部窗口(360B)+只在真追加时 reanchor（块高恒定，不再被思考流顶得往上飞）；④ 收起思考块补 text_changed+reanchor |

- 版本 0.99.22 / code 121；`app/AIConsole.3dsx` 7795680、`AIConsole.cia` 5551040（已拷 release/）。
- 包：`dist/AIConsole-0.99.22-pack.zip`（make_pack 校验 + 解包复核 OK）。
- 回归：新增 IE 趟 PASS；IM / DA / 3 PASS；7 仍 FAIL（摇杆滚上屏，改动前就在失败名单里）。
- **0.99.24（思考无上限）**：`Msg.think` 改动态指针（`think_cap/think_len`，初始 4096 翻倍 realloc，OOM 只报一次 `think: OOM`）；满员淘汰先 `msg_think_clear(0)`；`chat_reload_project` 清零前逐条 free；收尾 `res.reasoning` 仅在 `think_len==0` 时兜底。`CHAT_THINK_MAX`（chatapi.h）仍为 8192，仅作单次 reasoning 缓冲上限。构建 3dsx 7796288 / cia 5551552，`dist/AIConsole-0.99.24-pack.zip` OK。
- **0.99.24 真机推送**：经 ftpd（192.168.100.105:5000）推 `/3ds/AIConsole.3dsx` 与 `/AIConsole.cia`，`ftp_push.py` 回读长度双一致。链路延迟高（ping ~656ms），整包约 4 分钟。

## 2026-12-27 第二轮：0.99.25（code 124）——「键盘格」删旧页 + 思考改浮层

| # | 现象 | 状态 |
|---|---|---|
| 1 | 既有旧「键盘」面板页（拼音/英文键盘/清空/送到对话），又有新输入法页 = 两个入口 | ✅ 滑轨「键盘」格（g_tab==1）与 Y 键都直接 `chat_ime_enter()` 展开输入法（bind g_input + open_mode(ZH) + allow_send）；旧 PANEL_KEY 页不再可达。输入法收起/发送/切系统后 `g_tab` 归 0（回「选项」格）；`ask_to_keyboard()` 同走 `chat_ime_enter()`；流式期间十字键切进键盘格也补了触摸转发（live_pad_keys） |
| 2 | 思考疯狂吐字 → 一下占满屏并开始向下滚 | ✅ 思考正文**不再内联**进消息流：`live thinking` 时顶屏底部画固定 2 行小窗 `think_win_render()`（标题「正在思考… N 字 · 点[思考]看完整」+ 尾部一行 `think_tail_fit()`），不参与排版、不触发 reanchor；消息里流式期间连折叠标题也不画（`think_header_shown`），正文开始才出现「思 思考过程（N 字）▶」一行 |

- 完整思考：`g_think_open` 的含义改为"阅读浮层开着的那一条"。点下屏页眉「思考 ▶/▼」（`CHAT_BTN_THINK`，选项格页眉 `chat_think_button_draw()` 画）→ `think_view_render()` 盖住顶屏内容区：标题 + `text_next_line_bytes()`（text.c 新增公开 API）按行滚动（↑↓/摇杆，`think_view_scroll()`），B 或再点「思考」收起；流式期间点开默认贴尾巴跟随（`g_think_follow`/`think_view_follow()`），滚到底自动恢复跟随；B 在 `chat_live_tick` 里先收浮层、不当作取消请求。
- 修掉一个旧漏：`g_live_thinking` 以前只在"收到正文"时才清，失败/叫停/进屏都不清 → 现在 do_real_send 开头、流结束（含失败/叫停，并 `text_changed` 让标题出现）、chat_enter 都复位。
- 验收脚本同步：SCRIPT_M / SCRIPT_2 第二轮改为「SELECT 填短语 → Y 开输入法 → Y 发送」（旧流程是"已在键盘格直接 Y"）。
- 模拟器冒烟：IE PASS、M PASS（两轮 OK）、SB PASS、G PASS、T PASS；2 仍红（确认屏默认焦点老问题：A 点了允许，基线就在红名单）。完整回归未重跑。
- 产物：`release/AIConsole-0.99.25.3dsx` 7800084、`AIConsole-0.99.25.cia` 5554112；`dist/AIConsole-0.99.25-pack.zip` OK。

## 2026-10-10：字库升 8bit 灰度（抗锯齿）—— 代码完成，**待真机/模拟器验证**

用户反馈"字体太糟糕"。根因不是字形丑，是 **1bpp 每像素只有 0/1 两态**，
抗锯齿灰阶在生成期就被二值化丢掉了。

**已做**（6 文件）：
- `tools/mkfont.py` 新增 `--depth {1,4,8}`（默认 8）；`pack_gray()` 用 Pillow `BOX`
  面积平均，不设阈值；AFNT 升 **v2**（flags bit0-1 记位深）；自检新增 `gray_ratio`
- `app/source/gfx/font.c` 兼容 v1/v2；**位深编码 3 显式拒绝**；位图区双向校验；
  新增 `font_glyph_alpha()` / `font_glyph_alpha_row()` / `font_depth()`
- `app/source/gfx/render_2d.c` 新增 `canvas_blend()`；`r_glyph` 走按行展开 + 混合
- `app/source/gfx/render.h` 新增 `R_AlphaShade()`
- `app/source/ui/sc_lab.c` 巡检器去掉 1bpp 硬编码位寻址

**新工具**：`tools/check_font_aa.py`（判据，`--selftest` 反向验过）、
`tools/preview_screen.py`（400x240 顶屏实尺寸对照图）。

**已验证**：`--depth 1` 回归与旧版逐位一致；编译 rc=0 且改动文件零警告；
字库确已内嵌；判据正反双向通过；**模拟器 A 趟全部通过**（18 张截图，
汉字边缘有灰阶过渡、圆润无锯齿；5.05 MB 的 3dsx 启动正常）。

**顺带修掉两个既有 UI 缺陷**（均在 `sc_home.c`，与字库改动无关）：
- 「从电脑取文件」按钮 92 → 104px（6 全角字 96px 塞不进 86px 可用宽，
  常驻一条 `layout_overflow` 红）；
- 主界面键位提示原来用 `r_text` 画 —— **不进 `note_overflow`**，
  超宽只被静默裁掉（原串 276px / 可用 196px，「配 AI [L] 设置」用户从没看见过），
  且矩形高 12px < 字形格高 16px，每字底部 4 行被裁。
  改用 `w_line` 并把串缩短到量得准的 168px。同时删掉从未被引用的
  `HOME_BTN_VOICE`（死代码 + 加宽后会重叠）。

**⏳ 待做**：
1. 真机验证（模拟器已过，真机待用户在设备上确认；⚠️ 3dsx 涨到 5.05 MB）。
2. 字号放大（16→20）—— `TEXT_LINE_H=18` 被大量 UI 硬编码，需逐屏核布局。
3. ⚠️ **`r_text` 画的文本不受溢出判据保护** —— 全库还有若干处直接用 `r_text`,
   若将来发现某行被裁，先看它是不是走了这条路。


---

## 当前待办（2026-10-04）

| # | 任务 | 说明 |
|---|---|---|
| 1 | ~~字库模块 shfont 收尾 + U 趟验收~~ | **已完成**。⚠️ 趟次是 **V 不是 U** —— U 已被本仓库另一个并行会话的 `cupdtest` 占用，别混。见下表 |
| 2 | ~~豆包/httpx 传输层端到端验收~~ | **已完成**（见下表）。留着这行是为了说明：它曾经被标成"已完成"，但当时**代码根本不在** —— 印证了本文件顶部的口径：已完成 = 产物里能验证到 |
| 3 | ~~查 C 侧 3 条「检索 0 命中」~~ | **已完成（2026-10-04 18:5x）**。根因**不在** `gkb_search` 内部：**卡上内嵌的 BPE 词表是旧一代**（`app/data/guide_vocab.txt` 10-03 20:19 导出，而索引/模型用的是 `ckpt/bpe.pkl` 10-03 22:51 那代），4096 个 id 里3815 个对不上 → 倒排表全查错。跑 `export_vocab.py` 重新导出即修好，**X2 趟1/8 → 8/8 全绿** |
| 4 | ~~把 `gkb_extract()` 接进 `sc_guide.c`~~ | **已完成（2026-10-06 08:0x）**。`do_search()` 里改成**抽取优先、模型退为退路**（抽不到才 `gnn_generate`）。`GUIDE_ANSWER` 从 512 扩到 **1600**：3 句 × `EXT_SENT_MAX`(512) 最坏要 1600，缓冲不够会在**半句**处截断，而半句看起来仍像句话、不报错。ELF 已确认 `gkb_extract` 从 `do_search` 被调用（0x127df4）。⚠️ **未验证**：`extract_parity.py`（C↔Python 一致性判据）需要**宿主 gcc** 编 .so，本机没有 native gcc **跑不了** → 需在有 gcc 的机器（百度 AI Studio / Linux）上补跑 |
| 5 | **给过期 35+ 款游戏补别名表（`g_alias[]` 只有 31 项，KB 已 66+ 款）** | `shared/nnet/guide_kb.c` 的 `g_alias[]`/`g_game_names[]` 还停在 31 项 → **后 35 款从问句里永远认不出来**，限定游戏时 `gkb_search` 会过滤到别的游戏（不报错、只是答案错）。另：生成脚本自检报 **`gen_game_tables.py` 自检还报 70 款里有 4 款（gid 22/24/27/55）一条别名都没有**。修法：先把语料目录与 KB 同步（重跑 `build_kb.py`，注意目录正在被另一会话改），再跑 `python tools/guia/gen_game_tables.py --write` → `gen_cand_rows.py`（`g_cand_set[]` 行数 == `GKB_GAME_N`，不等则**编译不过**）→ `build.py` → 真机趟次验游戏列表。**未动手**：本机无工具链、改产品 C 源码无法编译验证，且目录正在被另一个会话改。见每日记忆 2026-10-05 |

⚠️ 第 5 条做之前**先看一眼语料目录**：`ls tools/guia/corpus/guide_*.txt | wc -l`
必须等于 `ckpt/guide_kb.bin` 里的 `n_game`，否则 game_id 坐标不可比，
改表只会把错位固化成"看起来是对的"。

⚠️ 抽取式（`shared/nnet/extract.c`）的验收趟是 **X2**（不是 X）：
`DEFAULT_EXCLUDE = {"X","X2"}` → **它不进常规回归**。
**🚫 2026-10-04 18:52 起用户要求：不许开 Azahar 测。所以现在不要跑
`python tools/azahar_test.py --passes X2`（它会启动模拟器）。**

**PC 侧替代验证（不开模拟器，零积分）**：
```
cd tools/guia
python c_side_sim.py          # 逐行复刻 C 侧检索链路，读真实产物，8 条用例
python verify_vocab.py        # 词表三方一致（也可 --fix）
python selftest_passes.py     # --passes 解析器 2080 次穷举
python selftest_x2_judge.py   # X2 判据 5 场景
```
⚠️ `c_side_sim.py` 验的是**复刻品**，验不到 `extract.c` 本身
（本机无 native gcc，C 代码不能在 PC 上编译执行）。
所以它能证明「检索链路 + 词表没问题」，**不能**证明
「切句 / UTF-8 / 选句在真机上对」—— 后者只有真机能验。

**X2 趟的真实状态**：2026-10-04 18:5x **在禁开模拟器之前**已实测
`PASS 8/8`（那次是真的跑过 Azahar 副本）。此后代码只动过
`azahar_test.py` 的**判据与解析器**（`extract.c` / `guide_kb.c` 未改），
所以 8/8 结论对 C 侧仍然有效。

## 【坑】"重训了 BPE" ≠ "卡上换了词表"（2026-10-04，抽取式 1/8 的真根因）

`app/data/guide_vocab.txt`（内嵌进 .3dsx）与 `tools/guia/ckpt/bpe.pkl`
（索引/模型用）是**两份产物**，靠人记得跑 `export_vocab.py` 保持同步。
BPE 重训过一次后没人重跑 →卡上跑旧一代词表，索引按新一代 id 建，
**4096 个 id 里 3815 个对不上**。

症状极具欺骗性：
- 2 条「检索 0 命中」（token 编出来了，`post_off` 查空）
- 4 条**命中了错误的段落**（比 0 命中更隐蔽 —— 有输出，看着像答案）
- **不报错、不崩、退出码正常**，X2 趟报1/8

★ **`id` 是位置，不是内容。** 两份表"V 和 merges 数都相等"，
集合甚至**完全不相交**（交集 0），但只有逐条比`id -> bytes` 才抓得到。

**已落地三道防线**：
1. `tools/guia/verify_vocab.py` —— 逐条比对三方（bpe.pkl / 卡上 / 索引头V），
   并能区分「纯顺序错位」与「BPE 又训过一代」
2. `tools/build.py` **构建期调用它**，不一致直接拒绝出包
3. 重训 BPE 后的**固定动作**：`train_bpe.py` → `export_vocab.py` → `build_kb.py`
   → **重跑 `verify_vocab.py`**。少任何一步都会静默错位

⚠️ 改 BPE 后**必须重建 `guide_kb.bin`** —— 索引里的倒排表是按 id 存的。

## 【坑】`--passes` 解析器被推翻过三次（2026-10-04）

同一个功能、同一行代码，三次不同错法。**每次都是把「用户想跑哪些趟」
当成了「字符串里出现过哪些字母」**：

| 版本 | 写法 | `--passes X2` 的后果 |
|---|---|---|
| ① 逐字符 | `[c for c in spec if c in PASSES]` | `2` 被丢 → **静默跑成 X 趟** |
| ② 子串 | `[k for k in PASSES if k in spec]` | `"X" in "X2"` → **同时跑 X 和 X2**，X2 全绿被 X 的断言判红，**汇总说「有断言不通过」** |
| ③ 切词 | `re.split(r"[^A-Z0-9]+", spec)` 整词比对 | 默认值`"".join(PASSES)` 是**连写串** `ABCD...UVWY` → 切出一整块认不出 → **什么都不跑直接退出** |

**现解法**：抽成 `parse_passes()`，从左到右**最长匹配扫描**
（先试 3 字符、再 2、再 1）。连写串与分隔串都对，`X2` 不会被拆。

★ 判据：`tools/guia/selftest_passes.py` —— 穷举 520 个趟次组合 ×
4 种写法（连写/逗号/空格/混合）= **2080 次比对**，外加
「`X2` 绝不能带出独立 `X`」这条性质。改解析器必跑它。

## 【坑】判据自己报错：探针全绿而汇总说FAIL（2026-10-04）

X2 判据里`fails = [l for l in enotes if "FAIL" in l]`
命中了探针的**汇总行** `汇总 OK=8 FAIL=0 跳过=0` ——
**一条 FAIL 都没有，判据反而报「有 FAIL 的用例」**。

根因是两类行"输出形状"一样：都含 `FAIL` 字样。
- 修法：只认**用例行**（`^exttest:\s*\[\d+\]`），
  且用正则 `\s\sFAIL\s` 匹配（探针格式是 `"%s  FAIL ..."`，**后置只有一个空格**，
  写死 `"  FAIL  "` 一条都抓不到）。
- 顺手加一条硬判据：**汇总行与逐条行必须对得上** ——
  探针自己数的和判据数的不一致，说明有一类被归到不同的桶里。
  这条能抓住「探针漏报」（汇总说 0 FAIL 但逐条有 FAIL 行）。

★ 判据：`tools/guia/selftest_x2_judge.py` —— 用探针源码里的**真实格式串**
造5 种场景（全绿/有FAIL/有跳过/探针漏报/桶分错），
每种都要求判据给出对应结论。**不测「判据在坏情况下会不会红」的判据，
就是永远绿的守卫。**

⚠️ 另一条：`expect(msg, problems)` 会把**同一个字符串**同时当
"通过时的说明"和"失败时的原因"印出来。只写一种文案就会出现
`[OK] 汇总与逐条对不上` 这种自相矛盾的输出
（铁律：断言对了不代表对的原因对了，要看**失败时的报法**）。

**模拟器侧当前没有别的待办。** 剩下两件只能在真机上做：

- CIA 形态到底给不给 `am:u`（步骤见 `真机验证_CIA安装.md`）
- 豆包链路真机复核（模拟器已端到端通，但真机的 soc/TLS 路径没实走过）

---

## 近期已完成（别重复做）

| # | 任务 | 完成证据 |
|---|---|---|
| 44 | CA bundle 内嵌 | `app/data/cacert.pem` + `tools/build.py` 第 242 行 bin2s 内嵌；`sdmc:/config/ssl/cacert.pem` 可覆盖（卡巴斯基 MITM 测试用） |
| 45 | 传输层 httpc → curl+mbedtls | `shared/httpx.h` 首行即声明；`shared/httpx.c` 07:51 |
| 46 | 豆包 provider | `shared/provider.c` 的 `fmt` 字段分流（**不靠名字判断**）/ `shared/doubao.c`；协议见 `3ds-ai\豆包通道技术交接.md` |
| 47 | 登录态模块 | ⚠️ **不在 `credfile.c`** —— 那是 10-01 的 API Key 凭据文件，跟豆包登录态无关（先前记错过一次）。实际在 `shared/httpx.c` 的 cookie jar + `shared/doubao.c` 的落盘（`sdmc:/3ds/aiconsole/doubao/cookie.txt`） |
| 48 | ✅ 豆包端到端实测 | `app/source/test/dbprobe.c` + autorun 的 `dbprobe` 指令。Azahar 实测：`传输层 = libcurl/8.4.0 mbedTLS/2.28.8 zlib/1.3.1` / `登录态校验 = 通过 · 最近会话：计算 1+1` / `聊天成功，回复 = 1+1等于2。` / `会话 id = 38445431088193282` |
| 49 | ✅ **语音输入链路**（按住 ZL 说话 → 云端 ASR → 追加到输入框） | 三层：`shared/voice.c`（采集，16360Hz PCM16，上限 5 秒 / 163600 字节，VAD 800ms 自动收尾；**时间基准用 `osGetTime()` 毫秒**）+ `shared/asr.c`（现场拼 44 字节 WAV 头 + multipart/form-data，provider 是**编译期白名单** siliconflow/openai，卡上 `asr.txt` 只许改 provider 名和 Key）+ `sc_chat.c`（编排，失败文案按 http 细分）。验收 **Y 趟**全绿。实测（**VAD 修好后**）：`voice: begin` / `voice: captured ms=970 bytes=31746 rms=41` / `voice: asr provider=openai ... bytes=31746` / `voice: fail http=-28`。⚠️ 表中那版数据是**修 bug 之前**的 `ms=240 bytes=7854`，只够一条，别拿来对形 |
| 50 | ✅ autorun 新增 `hold <键> <帧数>` 指令 | 见下面「新增指令」那条坑 —— 没有它，PTT 类交互**一次都跑不到**，而 UI 编排正是这个功能本体 |
| 51 | ⚠️ **改写成硬性前置：这张 Key 只能用 siliconflow，别用 openai** | 已实测：`api.siliconflow.cn` 在本机网络 DNS+TCP 0.09s+TLS1.3 全通；**`api.openai.com` TCP 直连超时**（curl 必然 -28）。所以 `provider=openai` 配上真 Key 也照样失败，屏上只说"没连上"，用户会去查网线查代理而永远查不到真因（已在 `asr.c` 表项加醒目注释）。`asr.txt` 里 `provider=siliconflow` + 真 `key=`，其余照旧：填表外的名字会被 whole-reject，与"文件没读到"现象完全重合，会让判据假绿 |
| 52 | ⏳ **真机端到端语音识别（语音链路里唯一没验过的环节）** | 前置：#51（siliconflow Key 写进 `sdmc:/3ds/aiconsole/asr.txt`），然后真机里 `hold ZL 12` 说句话。⚠️⚠️ **Azahar 里麦克风永远采不到真声音**（`LLE\\MIC` 开与不开实测 RMS 都是 0/1/5，LLE 的 MIC 要真 3DS 麦克风硬件）—— micInit/StartSampling 全部成功、只是数据全静音，所以"能开"和"有声音"在模拟器里必须分开判。**端到端识别只能在真机上验**，模拟器里最多验到 `HTTP 401`（连上了、只差 Key）。判据：`voice: ok text=...` 且 `ai_voice_calls` 递增；别把"Y 趟全绿"当成"认字认对了" |
| 53 | ✅ **VAD 曾把 system tick 当毫秒（语音"按了没反应"的真凶）** | `voice_silent_long()` 原写 `dt >= 268 * VOICE_VAD_MS`（268MHz tick/ms）→ **实际比的是 800 微秒**，按下 ZL 的第一帧就收尾，只录 240ms 送 ASR，屏上只有"识别失败"。改用 `osGetTime()`（毫秒）后实测 `240ms/7854字节` → **`970ms/31646字节`**。Y 趟加判据 2b（`ms>=600`）钉死。⚠️ 同理 Old 3DS 是 134MHz、New 是 268MHz，写死 tick 常数在旧小机上又是一倍误差 |
| 54 | ✅ **Azahar 麦克风静音，是硬限制不是 bug** | 配置键 `C:\\Users\\Kevin\\AppData\\Roaming\\azahar\\config\\qt-config.ini` 的 `LLE\\MIC`（默认 false）。实测改 true 后 RMS 仍是 0/2/5，**完全没有变化**。所以「麦克风能用」和「真能听到声音」是两件事，别拿"micprobe 采到 163600 字节"当成"能听清人话" |
| — | 网络栈缺失（顺带修的） | 主 App **原本没有任何 `socInit`**，`chatapi.c` 直接 `httpcInit(0)`。真机上这条路本来就不成立，只因常规回归全走 demo provider（不联网）而一直没暴露。现已在 `main.c` 补上 `socInit` + `hx_init` |
| 39/40/41 + **V** | ✅ 区域切换模块 + 动作协议 + 确认屏 + **验收** | `shared/locale.c`；探针 `app/source/test/featprobe.c` + autorun 的 `featprobe`。**全量 A–V 22 趟通过（188 张截图）**，V 趟 15 条断言全绿。实测：路径 `sdmc:/luma/titles/0004000000FFEE01/locale.txt`；小写 `usa/en` 落盘成 `USA EN`；**8 个非法 TID（含路径穿越写法）全拒 / 落地 0 个 / 目录条目 1→1**；非法区域·语言被拒且没冲掉原设置；撤销后文件消失、再撤销幂等 |
| — | ✅ 字库安全闸验收（同 V 趟） | `shfont_probe = 2（不安全）`、探到地址 `0x00000000`、`apply` 明确拒绝、没备份时也拒绝。**这个模块的"功能"就是"没实测地址就不动手"**，所以可验的正是那些拒绝分支 |
| — | ✅ 两个会话同仓库的隔离办法 | `tools/build.py` 新增 `AIC_BUILD_DIR` 环境变量（覆盖中间产物目录，不设时与从前完全一致）；验收改用同一份模拟器的**独立副本** `--azahar E:\Azahar\azahar_iso\azahar.exe`（SD 根跟着 exe 走，天然隔离）。原因见下面的坑 |
| 34/35/36/37/38 | CIA 专用 RSF / 双形态构建 / CIA 安装器 / 真机验证 / A–S 回归 | `shared/pkg_cia.c`、`app/AIConsole_cia.rsf`、`tools/build.py cia` |
| 26 | 屏探针版构建 + 细读 chat_enter/swkbd | 结论：不触发 swkbd，app 冻结在 `do_real_send` 阻塞 HTTP |
| 33 | M6 流式输出 | **已取消**（见 Error 定性：httpc 假阳性） |
| 28 / 22 | 闪退定性 / 日志取证 | **已取消**（证据链指向 httpc，随 45 号任务解决） |

## 语音链路这三处（都是"看起来绿着、其实什么都没验"）

1. **`VOICE_CAP_BYTES` 漏了 `/1000`**。写成 `VOICE_RATE * VOICE_MAX_MS * 2`
   （16360×5000×2 = 1.636 亿），而文件头注释和真实需求都是 163600 字节。
   `g_out[]` 就按这个宏开的，一编译静态内存直接爆。
   改完又连带 `asr.c` 的 `g_body` 装不下 —— 满 5 秒的 body 约 164KB，
   原先那个 5.2KB 的 `g_body` 只在真人按 ZL 时才溢出。

2. **自动生成的"证词"代替不了真判据**。
   如果 Y 趟不摆 `asr.txt` 夹具，探针必然走默认 provider，
   「配置读到没有」这条判据就**永远绿**。所以夹具故意写
   `provider=openai`（表内、非默认）：读到了报 `provider=openai`，
   没读到报 `provider=siliconflow`，两条路的字不一样，才判得出。
   ⚠️ 反过来用「表里没有的名字」是测不出来的 —— `asr_set` 对未知
   provider 直接 return false 不做 half-apply，现象和"文件没读到"完全重合。

3. **UI 编排必须单独跑一遍**。`micprobe` 直调 `asr_transcribe`，
   绕过 `sc_chat` 的状态机。而两帧拆分写错、结果往 `g_input` 追加越界，
   屏上统统只是"没反应"。所以 Y 趟有两段流程：`micprobe:` 前缀验采集层，
   `voice:` 前缀验 UI 编排，各自筛、互不替对方作证。

## 语音输入的性能优化（2026-10-04，用户要求"继续优化性能"）

用户要求"持续优化这个语音输入的性能"，外加两件事：**音量条 4 格 → 6 格**，
以及**不许开模拟器**。所以这一轮的验证手段全部是离线：
编译 + 反汇编 + `tools/voice_offline_check.py`。

### ⚠️ 先说清楚：真正的收益是带宽，不是 CPU

「抽样算 RMS」那点改动（`VOICE_RMS_STRIDE` + u16 整字读）在 CPU 上**几乎没得省**：
`measure_rms` 每帧只跑几十到几百个采样，STRIDE=3 和全扫都只是"几十次循环"，
一帧 16.6ms 里占比可忽略。别拿这个报性能提升。

真正省下来的是**上行**：录满 5 秒、实际说话 1.5 秒时，
`voice_pcm()` 现在只把"有声音"那一段交给 ASR，
上行 **163500 → 49050 字节（省 70%）**；UI 上用户感受到的是"松手后转得快"。

### 优化清单

| 项 | 改前 | 改后 | 备注 |
|---|---|---|---|
| 音量条 | `[==  ]` 4 格 | `[======]` 6 格 | 用户要求；档位 7 档按**量级**分（50/200/400/800/1600/3200），线性等分会把说话全挤在第 1 格 |
| RMS 抽样 | 全扫，每采样 2 次 `ldrb` | 3 取 1，1 次 `ldrh` | 循环次数 1/3 |
| 只传有声段 | 整段 164KB 走 multipart | 只发 `[第一处有声, 末处有声]` | 零拷贝，指针指进 `g_out` 内部 |
| curl 连接超时 | 20s（> 总超时 12s，形同虚设） | 8s | 必须小于 `CURLOPT_TIMEOUT`，否则"域名连不通"永远被总超时盖住 |
| ASR 总超时 | 25s（界面冻住近半分钟） | 12s | 一次 ASR 用不了这么久 |

### ★ VOICE_RMS_STRIDE 必须是质数（3）——这轮踩出来的

步长是 `STRIDE` 个采样，于是**任何周期整除 STRIDE 的纯音**都会让抽样每次
撞在同一个相位上，等于只读了信号的一个值。`tools/voice_offline_check.py`
的 B2 扫描（周期 2..16 个采样）实测：

```
STRIDE 2 → 翻车周期 2,6,10
STRIDE 3 → 翻车周期 3,9,15      ← 取了
STRIDE 4 → 翻车周期 2,4,6,10,12 ← 改前
STRIDE 5 → 5,15      STRIDE 7 → 7
STRIDE 6 → 2,3,6,9,10,15       STRIDE 8 → 2,4,6,8,10,12
```

改前 STRIDE=4 时，"削顶方波"那条用例 full=12768 而 stride=**25536**
（相对误差 100%）。8kHz / 4kHz 纯音都在 16360Hz 采样的带内（Nyquist 8.18kHz），
所以这不是假想敌。取质数把隐患数压到只剩 P=STRIDE 一个。
**代价**：3 比 4 多 1/3 循环 —— 换"某个高频音不会让表头读数翻车"，划算。

### ★ 首尾"贴边裁"会咬字 → 改成留白裁（150ms）

第一版 `voice_pcm` 是**贴边裁**：从第一处过门限的字节起、到最后一处止。
2026-10-04 用**两路并行资料搜集**查证（两路互不重叠，一次拿回）：

- SenseVoice 系工业部署普遍给语音段**前后各补**：vad 的 `speech_pad_ms=300`、
  WebRTC VAD 前后各延 150ms，理由"保住起始/结尾音"、"你好啊 别把开头的你切掉"。
- Whisper 那边的反方向意见：长静音会喂出幻觉（反复重复的短语），
  主张转录前去静音。

**两边都只是社区经验，没有官方文档级别的一致结论** → 取中，且补 300ms 会
把省下的带宽还回去大半。所以定 `VOICE_EDGE_PAD_MS 150`（= 4908 字节），
`voice_pcm` 在 loud 区间两头各回吐一份再夹回 `[0, g_total]`：

```
录满 5.00s 只说 1.80s：上行 163500 → 58866 字节（省 64%）
                         贴边裁时是省 70%，留白之后是 64%
```

⚠️ clamp 顺序不能反：必须先扩张再夹取，反了会发出越界长度。
⚠️ 这条**未经真机验证**（识别率对比只能在真机上做）；`VOICE_EDGE_PAD_MS`
是独立常量，真机上觉得咬字就往 300 调、觉得啰嗦就往 50 调。

### ★ 复刻脚本里的常量必须"同源"，不许在脚本里另抄一份

`voice_offline_check.py` 的 A 段直接从 `shared/voice.c` / `shared/voice.h`
抠 `#define` 的数值、从 `sc_chat.c` 抠 `voice_bar` 的档位门限、
并核对 `voice_pcm` 的三道守卫字符串还在。脚本里写死的任何假设，
都能在源码里对上号，否则就是 FAIL。
**不抠到就 FAIL，绝不给兜底默认值** —— 给默认值会让脚本在源码改坏后照样绿。

这条规则当场就抓到两个自己的 bug：
- `VOICE_MAX_MS=5000` 是**毫秒**，我第一次当字节封顶用，
  于是每段都撞 5000 字节上限，C 段所有用例都显示 100% 没裁 → 假象。
- 造的测试信号周期正好被 STRIDE 整除 → 相对误差全是 0.0%，
  看着漂亮其实什么都没测（见"永远绿的守卫比没有更坏"）。
  补了定种子 LCG 伪噪声（子相位乱）之后才测出真实的 0.1~0.3%。

### ★ 不开模拟器，怎么验"状态行没撑爆 384px"

`app/data/font.bin` 是本地生成的 AFNT v1 字库（7573 字形），
脚本直接解析它的 index 表拿到每个码位的 `advance`，
复刻 `app/source/gfx/text.c` 的 `text_width()` 去量字符串。
**量的是真字库，不是估算** —— 于是"6 格条会不会撑破布局"
在不开模拟器的前提下也能举证：

```
最宽：'正听…[======] 5.0s 松 ZL' = 170px（上限 384，余量 214）
4 格条 150px → 6 格条 170px（多 20px）
全部 357 条候选状态行（7 档 × 51 个时长）都在 384px 内
```

这条已经挂进 `tools/guia/verify_all_offline.py`，一键跑。

### ⚠️ 仍未经真机验证的部分

- 端到端识别（麦克风 → 云端出文字）：**只能真机验**，Azahar 里麦克风永远静音。
- 真机上 `sent` 是不是真的小于 `captured`：`do_asr` 里已经把两个数
  分开印在 `voice: captured ms=… bytes=… sent=…`，真机上比对这两个数即可。
- `measure_rms` 的抽样误差是**复刻品**测的，验不到 C 代码本身
  （本机无 native gcc）。反汇编侧只验到了"指令形态对"：
  `voice_pump` 里是 `ldrh` + `add lr, lr, #6`（步长 6 字节 = 3 采样）。
- 两段话之间的静音**故意保留**在一段上行里（裁头尾不裁中间）：
  切掉中间的停顿不会省任何带宽，却要多拷一份。中间静音对 ASR 无影响。

## 新增指令 `hold <键> <帧数>`（给 PTT 类交互用）

`key` 只向主循环报**一帧**。单帧按键在 `sc_chat` 里只会被读成
"按下又立刻松开" —— 200ms 都没到，直接判成误触。
于是 UI 编排那条路**用 `key` 一辈子跑不到**。

⚠️ 顺带一个坑：`autorun_tick` 里 `const ArStep *s` 是只读的，
`case AR_HOLD:` 里想夹逼 `s->n` 直接编译不过（read-only object），
得先抄一份到局部 `int`。
另外换脚本时必须清 `g_hold` —— 上一段脚本若按住键没走完就被换掉，
新脚本第一步会"莫名其妙按着一个键不松"，而屏上完全看不出来。

## 上一个会话的坑（别踩）

- **Task #26 编号的双关**：`10-04.md` 日志里写的 `Task #26 CPU 升频` 和任务清单里的
  `#26 构建屏幕探针版` 是**两个不同的编号体系**（一个是任务 id，一个是 TaskCreate 序号），
  查的时候别搞混。
- 闪退假阳性：`httpc` 的 HTTPS 测试在 Azahar 里必然成功（`http_c.cpp` 无条件关证书校验），
  所以"网络通了"永远是绿灯 —— 这条已随 45 号任务换成 curl+mbedtls 而结束。
   - `osSetSpeedupEnable` 返回 void，`boost_rc == 0` **不等于升频成功**（status.txt 里标 `(unverified)`）。
     真正硬的判据是 `dual_rc == 0`（带 2 秒握手，证明探针线程真的被调度）。

## 【坑】两个会话同时在这个仓库上干活（2026-10-04 首次遇到）

用户可能同时开着两个会话，各做各的（当时另一个在做离线攻略 AI）。它们会抢
**四样东西**，而且每一样都会让**双方都拿到不可信的结论**：

| 抢的东西 | 现象 | 后果 |
|---|---|---|
| `app/build/`（中间产物） | `reopening xxx.o: Permission denied` / `cannot find xxx.o` | 更坏的是链接到**一半旧一半新**的 .o，产出一个没人能解释的二进制 |
| SD 卡上的 `3ds/aiconsole/autorun` | 一方的脚本被另一方覆盖（实测 09:01 写的被 09:02 覆盖） | 跑的是别人的脚本，还以为在验自己的东西 |
| 同一个 Azahar + `status.txt` | 验收脚本会清场（`clear_pass_artifacts`），把对方 status.txt 删掉 | 断言读到空文件，报出一堆**假的失败** |
| 同名进程 | 一方的 `taskkill /IM azahar.exe` 杀掉另一方的实例 | 跑到一半 `[WinError 5] 拒绝访问`，且**看起来像随机故障** |
| `boot.log`（sdmc 里的运行日志） | 两个实例**交错写**：最后一行是另一个进程留下的 | 拿"最后一行当崩溃点"会归到错的地方 —— 实测把一次 G 趟假 `rc=1` 当成 ASR 网络卡死去查了一轮 |
| 连着跑两趟（同一 sdmc） | 第二趟 4 秒就 `rc=1` 退出，日志里却印着上一趟的 `已还原主程序 ...（N bytes）` 且 **N 与当前产物对不上** | 伪失败。清掉残留实例 + 重跑即绿（实测 13s / 4 张图全 PASS）。⚠️ **别拿这个 N 去推断"构建产物变了"** —— 它就是被抢的痕迹 |

**隔离办法（已落地，两个会话都能用）**：

- 构建：`AIC_BUILD_DIR=<私有目录>` 再跑 `tools/build.py`。
  不设该变量时行为与从前**完全一致**，所以对单会话透明。
- 验收：复制一份模拟器安装到别处（它带 `portable.txt`，SD 根跟着 exe 走，
  天然隔离），用 `--azahar <副本>/<副本>.exe` 跑。
  实测可行：`E:\Azahar\azahar_iso\`（170 MB，复制 ~10 秒）。
- **副本的 exe 要改名**（如 `azahar_iso.exe`）：脚本启动前会按**进程名**
  清场（`kill_stale_azahar`），两边同名就会互相误杀 ——
  实测症状是跑到一半 `PermissionError: [WinError 5] 拒绝访问`（启动不了）。
  为此 `kill_stale_azahar` 已改成接受 `image` 参数、
  由调用点传 `os.path.basename(ctx["azahar"])`，
  **不再写死 "azahar.exe"**（写死的话改名副本的残留也清不掉）。

⚠️ **同一个文件被两边同时改**：连 `tools/azahar_test.py` 都会被两边同时编辑。
已经因此出过两次事：

1. **趟次编号撞车** —— `SCRIPT_U` 被 `cupdtest` 占了，
   所以区域切换的验收趟**叫 V**（原来 BACKLOG 写的是"没有 U 趟"，已改）。
2. **`pick()` 重构漏改调用点（2026-10-04，隐蔽且致命）** ——
   `pick` 原本是 T 分支里的**局部闭包**，隐式捕获 `notes`；为了让 U 趟也能用，
   它被提到函数级并改成**必须显式传 `pool`**。但 T 分支里 **14 处调用点没跟着改**，
   于是 T 一跑到第 4 条判据就抛
   `TypeError: pick() missing 1 required positional argument: 'pool'`，
   **整个回归当场中止**（不是报一条失败，是后面所有趟次全不跑）。
   - 为什么"之前明明全绿"：改动发生在两次回归之间，而没人重跑。
   - 教训：**把一个闭包提成带参数的函数时，必须把所有调用点一起改**；
     而且这种错在静态检查里看不出来（Python 只在真正执行到那一行时才抛），
     只能靠"改完立刻重跑一趟"发现。
   - 已修（14 处补上 `, notes`），并加了语法+扫描校验：仓里现在 **0 处单参数 `pick()`**。

动 `tools/azahar_test.py` 之前**必须重新读一遍**，别凭记忆改 —— 它是两边共用的文件。

## 【坑】"加了趟" ≠ "趟会跑" —— 写死的默认趟次列表（2026-10-04）

给 `PASSES` 加了 U/V 两趟、断言写好、单独跑都绿，然后跑全量，汇总行是：

```
结果：PASS —— 趟次 A, B, C, ..., T 全部通过（184 张截图）
```

**U 和 V 压根不在列表里**，而退出码 0、汇总说"全部通过"。根因：

```python
ap.add_argument("--passes", default="ABCDEFGHIJKLMNOPQRST", ...)   # ← 写死的
```

- 加一趟只需改 `PASSES` 字典，**但不同时改这个字符串，它就永远不会进默认回归**；
- 而"漏跑"**不报任何错**：汇总照旧 PASS、退出码照旧 0。
  这是最坏的一类失效 —— **一个永远绿的守卫比没有更坏**，因为它会让人以为验过了。
- 连累的不止一处：本仓库另一个会话加的 U 趟，同样从来没在默认回归里跑过。

**已修**：`default="".join(PASSES)`（取字典键的插入顺序）。
以后新增的趟自动进默认列表，这个坑从结构上消失。
（改完实测 `PASSES` 已涨到 A–W，默认值自动跟着变。）

**规矩**：加完一趟必须跑一次全量，并**在汇总行里亲眼看到那个字母** ——
不能只看退出码。

## UI 结构（2026-10-04 改版，动按钮前先读这段）

用户反馈"UI 设计有问题"，于是重排了主界面并把"选服务商"补上。

```
主界面底屏（2×3）：
  y=150  [ 开始对话 ] [ 服务目录 ] [  设置  ]
  y=114  [ 离线攻略 ] [ 已设区域 ] [ 内容更新 ]
```

- **「配 API Key」这一格没有了** —— 按服务商配凭据是**服务目录**的职责。
  "这把 Key 是哪一家的"只有那一屏说得清，主界面上单放一个按钮
  反而要求用户先知道这个区分。
- **「服务目录」= 切换豆包/其他 API 的入口**。7 家全列出来，状态分三种：
  离线演示（不用凭据）/ 豆包（已登录·未登录，走扫码）/ 其他（已配 Key·缺 Key）。
  按 A = 切过去；**这家还没凭据就顺手带你去配**（豆包去扫码屏，别的去 Key 屏）。
- **「设置」= `SCREEN_SETTINGS`**（原来只能按 START 进，现在有按钮了）。

### ⚠️ 动主界面按钮前必须重数一遍验收脚本的触摸点

全脚本只有 **3 条 `touch`**，其中依赖主界面按钮的两条是**硬编码坐标**：
- `(82,168)` → 必须仍是「开始对话」（故 CHAT 保持最左格、宽 92）
- `(264,129)` → 「内容更新」（第二排未动）
- `J_BTN_KEY=(238,168)` 在脚本里**定义了但没被任何 touch 用过**，
  所以这一格换成「设置」不会让既有趟次失败 —— 但这是**运气，不是设计**。

### 版面护栏

主界面底屏加了一条：
`w_vbounds((int)(y+0.5f), (int)HOME_BTN3_Y)` —— 说明文字 + 配置路径面板的底边
越过第二排按钮顶边就记一次 `layout_voverflow`。
起因：2026-10-04 实测说明写成 3 行（48px）时，「配置路径」面板落到 86..122，
与第二排按钮（114 起）**重叠 8px**，路径被压掉一半 ——
**两个 Rect 各自都合法，读代码看不出来，是截图照出来的**。
现在回归里的 `layout_voverflow` 会直接报。
