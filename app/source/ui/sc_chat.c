/*
 * sc_chat.c -- 对话屏
 *
 * 双屏分工（§4.7）：
 *   上屏 = AI 说的话 + 你说的话，整段往下读（事实区）
 *   下屏 = 你要说的话：当前输入、发送、调键盘（操作区）
 *
 * 输入**用系统自带的软键盘（swkbd）**，不自己画：系统键盘自带中文输入法、
 * 预测和符号，自己做的最好结果也只是"接近"，还多出一堆布局和输入法的坑。
 * 想加的功能（快捷短语、语音）放在键盘外面那层 UI 上一样能用。
 *
 * 关于卡界面：网络请求是阻塞的，直接在按 A 的那一帧发请求，
 * 用户会看到屏幕冻住好几秒而不知道发生了什么。所以拆成两帧 ——
 * 第一帧先把「正在问…」画出来，第二帧才真的发请求。
 *
 * ── M6 流式上屏：为什么要在回调里自己出帧 ──────────────────────────
 * main.c 的帧循环是 handle() → render()，中间**没有插入点**；
 * 而流式读取是一个跑在 handle() 里的阻塞循环，几秒钟不返回。
 * 如果什么都不做，用户看到的就是"按了发送 → 冻住几秒 → 整段回复啪地出现"，
 * 流式白做了。
 *
 * 所以让流式回调**直接把当前消息刷到屏幕上**（r_target / r_begin /
 * render_top / r_end）。这不会和主循环打架：请求期间整个 app 就卡在这个
 * 回调里，主循环的 render 还没轮到；回调出完帧再回到读取循环，
 * 主循环最后再画一次同样的内容 —— 幂等，不影响任何状态。
 *
 * 代价是每次出帧都有 SD 图层的开销（我们是 CPU 光栅化 + 整屏清屏），
 * 所以用**节流**：每 60ms 或累计 24 个 token 才刷一次。
 * 3DS 上"每秒刷十几次"人眼就已经是连续的了，刷太勤只会掉帧。
 */

#include "screen.h"

#include "actions.h"
#include "agentdoc.h"
#include "app.h"
#include "asr.h"
#include "autorun.h"
#include "bootlog.h"
#include "chatapi.h"
#include "chatlog.h"
#include "codebox.h"
#include "dock_ui.h"
#include "credfile.h"
#include "keystore.h"
#include "phrases.h"
#include "projects.h"        /* projects_active/count —— 按任务分历史（proj_slot） */
#include "provider.h"
#include "doubao.h"
#include "render.h"
#include "shot.h"
#include "voice.h"
#include "widgets.h"
#include "ime.h"   /* B 键统一处理要读 ime_input() / ime_reset() */

#include <3ds.h>
#include <math.h>            /* ctx_ring_draw 每环一次 cosf/sinf */
#include <stdarg.h>          /* vlog()：语音黑匣子 */
#include <time.h>            /* time()：每条消息的时间戳 */
#include <stdio.h>
#include <stdlib.h>   /* 2026-12-27：思考内容的动态缓冲（realloc/free） */
#include <string.h>
#include "uistr.h"

/* 内存里保留多少条。★ 从 24 提到 48：
 * 24 条大概只够 12 轮，用户一开新话题就把前面的挤掉了，而**磁盘上其实还在** ——
 * 屏幕上却看不到，等于白存。每条最大约 2KB（正文 1KB + 思考 1KB），
 * 48 条约 96KB，对 64MB 的机器不算负担。 */
#define CHAT_MAX   48
#define CHAT_TEXT  150      /* 用户一条输入的上限（软键盘里也就打这么多） */
/* ★ 2026-12-20：1024 → 8448。HTML 代码框（MSG_CODE）要把整份 file.write
 *   内容放进来（上限 8192 字节），1024 只能装下千把字。48 条 × 8.4KB ≈ 405KB
 *   静态区 —— 对 64MB 内存不算负担；正常聊天消息仍由 push_reply_chunks
 *   按 REPLY_CHUNK(1023) 切块，只有代码框这条单独的路径用到这么大。
 *   流式增量那边**单独收紧**到 REPLY_CHUNK（见 on_delta），别跟着涨。 */
#define CHAT_AITXT 8448

/* 每次请求最多带几条上下文。这是**界面侧**的意愿上限（"我最多愿意给这么多"），
 * chatapi 那边还有一道独立的 40KB 字节预算兜底（"装得下才算数"）。
 * 两道上界各自成立：这里管的是"给多了没意义且烧钱"，那边管的是"给多了放不下"。
 *
 * ★ 2026-12-09：8 → 24，与 CONFIG_CTX_MAX / chatapi 的 CTX_MAX_TURNS 三处对齐。
 *   原来 8 条太小 —— 长回复会被切成多块（一条 ≠ 一轮），8 条经常只够
 *   两三句话；用户设成 12 轮，实际还是只带 8 条。真正的闸门是 40KB 预算，
 *   它装不下会从最早的开始丢，所以放宽条数不会把请求撑爆。 */
#define CHAT_CTX_TURNS 48

/* ── 每条消息是什么"类型" ──────────────────────────────────────────
 *
 * 为什么要显式分类型（而不是靠 `mine` 一个 bool 撑着）：
 * 屏幕上一排消息里，用户要能一眼分出"这句是我说的 / AI 答的 /
 * 它想了个动作 / 动作后来怎么样了"。只靠 mine 的话，动作结果和
 * 系统提示都只能画成"我"或"AI" —— 那是在**说谎**，而且用户很快就会发现。
 *
 * ★ 徽章必须与"这条进不进上下文"解耦：MSG_ACTION 不进上下文
 *   （skip=true），但它在屏幕上要有自己的样子。 */
typedef enum {
    MSG_ME = 0,     /* 用户说的 */
    MSG_AI,         /* AI 的回复（正文） */
    MSG_ACTION,     /* 动作的执行/拒绝结果（界面自己记的一条，不进上下文） */
    MSG_SYS,        /* 开场引导语、发送失败提示这类（同样不进上下文） */
    MSG_CODE,       /* ★ 2026-12-20：file.write 写出的 HTML 代码框（不进上下文） */
} MsgKind;

typedef struct {
    MsgKind kind;
    /* 这条算不算"真的说过的话"。占位文案（正在问…）、失败提示、
     * 以及开场引导语都要置 true —— 它们是我方界面写上去的，
     * 不是对话内容。混进上下文会让模型以为自己说过那些话，
     * 或者把「抱歉，发送失败」当成人设的一部分照抄给下一轮。 */
    bool skip;
    char text[CHAT_AITXT];
    /* 思考内容。**空串 = 这条没有思考**（关掉档位、或那家不返回）——
     * 那是正常情况，不是错误，界面上就是"没有那一行"。
     *
     * 展示时是**贴在正文上面的一块**，可以收起/展开，不是正文的一部分：
     * 混进正文会让用户以为 AI 在回答里自言自语。 */
    /* ★★ 2026-12-27：思考**不设固定上限**（用户："思考应该是可以无上限的，可能有长任务"）。
     *   改成堆上动态缓冲：初始 4KB，不够就翻倍 realloc，直到内存真的用尽
     *   （那时保留已有内容 + 记一条 OOM，不崩）。NULL = 这条没有思考。
     *   容量/长度单独存着，避免每段 delta 都 strlen 一遍（长思考 O(n²)）。 */
    char  *think;
    size_t think_cap;   /* 分配容量（含结尾 NUL） */
    size_t think_len;   /* 当前长度（不含 NUL） */
    /* 这条是什么时候说的（unix 秒；0 = 不知道，比如老版本写的记录）。
     * 存在消息里而不是渲染时取"现在"—— 一屏里十条消息全都显示同一个
     * 时间，那是刚启动的画面，不是它们真正说过的时间。 */
    unsigned ts;
    /* ★ 2026-12-20：MSG_CODE 专用 —— 头行显示的文件名、以及「运行」按钮
     * 要打开的真实路径（file.write 在 L4/L5 下可以是 out/ 之外的绝对路径）。 */
    char label[80];
    char fpath[200];
    /* 2026-12-27：代码/HTML 卡片展开状态（默认折叠，只预览前两行；
     * 下屏页眉「展开/收起」切换）。按消息独立记，翻上去看旧卡片仍保持原样。 */
    bool code_open;
} Msg;

static Msg  g_msgs[CHAT_MAX];
static int  g_count;

/* 用户那条：kind == MSG_ME。用函数而不是再存一个 bool ——
 * 两个字段表示同一件事，迟早会出现"kind 改了、mine 忘了改"的那一天。 */
static bool msg_mine(int i) { return g_msgs[i].kind == MSG_ME; }

/* 每条消息的折行数缓存（0 = 还没算过）。
 *
 * 为什么必须有：msg_lines() 算一次要 snprintf + text_line_count()（要按
 * UTF-8 逐字算显示宽度），而 reanchor() 会对**当前所有**消息各算一次。
 * 流式输出时每个增量都调 reanchor（见 live_delta），
 * 16 条消息 = 每帧 16 轮重算 —— 实测把对话屏压到 **6.97 fps**，
 * 而同机其它屏约 10.7（其它屏没有这份开销）。
 *
 * 规矩：**谁改 g_msgs[i].text 谁清 g_lines[i]**，改完下次访问自动重算。
 * 这条规矩漏了会表现为"滚动位置不对/底部对不齐"，而且只在长消息上偶发。 */
static short g_lines[CHAT_MAX];

/* 文本变了 → 缓存作废。只有这一个入口，不许在别处直接写 g_lines。 */
static void text_changed(int i)
{
    if (i >= 0 && i < CHAT_MAX)
        g_lines[i] = 0;
}
/* ★ 2026-12-04：滚动改成**像素模型**，替掉原来的 g_scroll（按条跳）+ g_intra
 *   （只对最后一条生效的条内偏移）。
 *
 *   原模型的问题正是用户报的那句"像一页一页翻动"：往上翻一步 = 换一条消息，
 *   而一条消息就是三五行的整块 —— 屏幕上"唰"地跳一整块过去，读起来像翻页。
 *   而 g_intra 只对最后一条生效，翻到中间那些消息就完全没有细粒度了。
 *
 *   新模型只有一个量：**内容顶端相对阅读区顶端的像素位置**。
 *     0    = 从最早那条的顶上看（内容比一屏短时自然就是 0）
 *     负值 = 已经往上推了 -g_top_px 像素（正在看**更晚**的内容）
 *     下限 = 视口高 - 内容总高（末尾贴住阅读区底部，也就是"最新"）
 *   ⚠️ 方向别记反：负得越多越接近最新，0 才是最早。
 *      上一版注释把这一条写反了，而代码是对的 —— 这种注释比没有更坏。
 *   于是"翻多少"和"翻多少像素"是同一件事，不存在跳整块。
 *
 *   ⚠️ 高度必须用 msg_lines()（它按 text_line_h 换成像素）来算，
 *   不能用"行数"直接比 —— 字号档位会把 text_line_h 改掉。 */
static float g_top_px;

/* ★ 2026-12-04：要不要**自动跟着最新内容走**。
 *
 *   之前只有一个行为：每来一段增量就 reanchor（= 跳回最新）。
 *   于是流式回复期间用户想往回读一段，推摇杆刚挪开，下一个 token 落地
 *   就把他拽回底部 —— 手感是"摇杆失灵"。而且请求整个阻塞主循环，
 *   连按键都读不到，看起来就更像卡死。
 *
 *   现在它是用户意图的锁存：
 *     true  —— 自动跟随（默认；发新消息、滚到最底都会重新置上）
 *     false —— 用户自己翻到上面去了，**新内容不许再动他的视口**
 *   滚回最底部（at_newest）时自动恢复 true，不用额外按钮。 */
static bool g_follow = true;

/* ★ 摇杆滚动（2026-10-23）：连续量 + 余数。
 *
 *   摇杆是**模拟量**，十字键是**开关量**，两者不能共用同一份计数：
 *   开关量每次按下走一格，模拟量则在按住期间每帧都要按"推了多少"累积。
 *   所以这里加两个状态：
 *     g_stick_acc  推杆累积量，累到 STICK_STEP 才走一格（推得深累得快，
 *                  轻推慢、推到底快 —— 手感靠这个，不是靠加速度）
 *     g_stick_was  上一帧有没有推到死区外。**松手要清累积**：不清的话，
 *                  轻轻推一下攒了半格，松手后再推一下就会"凭空"多跳一格，
 *                  用户会觉得滚动在乱跑。
 *   方向：上推（dy 为负）= 往回看更早的消息（g_scroll 减）。
 */
#define STICK_DEAD   40      /* 死区：回中抖动约 ±5，40 大约"推到 1/4 才算动" */
#define STICK_ACC    10      /* 每帧最小累积量（死区边缘时的速度） */
#define STICK_STEP   48      /* 累积到这个数走一格（死区边缘约 5 帧一格） */

static int  g_stick_acc;
static bool g_stick_was;

/* 下屏滑轨当前格：0 = 聊天，1..4 = 键盘/项目/文件/浏览。
 * 声明放这么靠前，是因为 chat_enter() 要用它，而它在文件前半部分。 */
static int g_tab;
static char g_input[CHAT_TEXT];

static char g_key[CREDFILE_KEY_MAX + 1];

/* 底屏按钮矩形：render 与 handle（触摸命中）共用同一份，防止两处漂移 */
#define CHAT_BTN_W 144.0f
#define CHAT_BTN_Y 124.0f
#define CHAT_BTN_H 36.0f
static const Rect CHAT_BTN_SEND = { W_BOT_MARGIN, CHAT_BTN_Y, CHAT_BTN_W, CHAT_BTN_H, 0 };
static const Rect CHAT_BTN_KBD  = { W_BOT_MARGIN + CHAT_BTN_W + 12.0f,
                                    CHAT_BTN_Y, CHAT_BTN_W, CHAT_BTN_H, 0 };

/* ── 语音按钮 ────────────────────────────────────────────────────
 * 刻意**不挤进主按钮行**：那一行 144×2 + 12 = 300，正好是 W_BOT_USABLE，
 * 再塞第三个必然超宽 —— 版面护栏（w_overflow）会记一笔，
 * 而真正的问题是"发送/键盘"这两个主操作被一起挤小。
 *
 * 所以放在底屏页眉右侧那块本来就空着的 24px 里。
 * 页眉只有左边一个标题，右边从来没画过东西 —— 这是唯一不碰
 * 主操作布局的位置，也顺手避开了"三个按钮看起来同级"的问题。
 *
 * ★ 宽 70 不是拍的，是按**最长标签**量的（2026-10-18 用 font.bin 实测，
 *   见 tools/_probe_adv.py 的口径）：
 *     无麦 32 / No mic 44 / 识别中 48 / Listening 57 / 语音 ZL 50 /
 *     Voice ZL 52 / 录 12s 33 / Rec 12s 52
 *   最长 57，加护栏余量 6 → 63；给到 70 是连"以后再长一点的译文"一起留。
 *   ⚠️ 旧宽 58（可用 52）本来就是**超宽**的：英文 Listening=57、录音时
 *   "录 12.3s"=69 都会越过按钮框 —— 只是没有一趟验收在录音态渲染对话屏，
 *   所以这个溢出一直没被护栏抓到。真机上手指按着 ZL 说话时，那个标签
 *   会画出按钮、压到页眉上去。 */
/* 2026-12-27：文案从「语音 ZL」改为「按住ZL说话」，按钮加宽到 96 装得下。 */
#define CHAT_BTN_MIC_W 96.0f
#define CHAT_BTN_MIC_H 19.0f
static const Rect CHAT_BTN_MIC = { R_BOT_W - W_BOT_MARGIN - CHAT_BTN_MIC_W,
                                   3.0f,
                                   CHAT_BTN_MIC_W, CHAT_BTN_MIC_H, 0 };

/* ── 「思考」按钮 ──────────────────────────────────────────────────
 * 与语音按钮同一行（页眉右侧那块 24px）：主按钮行已经 144×2=300 占满，
 * 再塞必然超宽。位置放在语音按钮**左边**，中间留出标题的地盘。
 *
 * ★ 只在真的有思考内容时才画 —— 没有内容时它就是一个"点了没反应"的键，
 *   那正是这个项目一直在躲的东西。
 *
 * ★ 箭头 ▼/▶ 而不是 ▾/▸：后两个码位（U+25BE/U+25B8）**不在字库里**，
 *   画出来是豆腐块 —— 旧版这里一直是个空心方框，还占了全宽。
 *   ▼/▶ 在库（advance=16）。实测 "思考▼"=48、"Think▼"=52，
 *   按钮可用 62-6=56，两种语言都过得去（英文余量 4px，见下方排布注释）。 */
#define CHAT_BTN_THINK_W 62.0f
#define CHAT_BTN_THINK_H 19.0f
static const Rect CHAT_BTN_THINK = { 170.0f, 3.0f,
                                     CHAT_BTN_THINK_W, CHAT_BTN_THINK_H, 0 };

/* ── 「思考强度」按钮（从设置屏搬过来的那个旋钮）───────────────────
 * 放在页眉标题右边：标题改成短名（S0156「对话」）之后，x10..42 是空的，
 * 而 THINK/MIC 两个钮仍停在原处（170..232 / 240..310）不动。
 *
 * ★ 宽 116 不是拍的：英文 "Think·Medium" 实测 102px（ proportional 字体：
 *   i=4 / m=12 / 空格只有 3，不是早年估的 104），w_button 的溢出判据是
 *   b.w-6 = 110。102 ≤ 110 留 8px 余量 —— 译文再加长一两个字母也稳。
 *
 * ★ 服务商不支持时**整个按钮不画**（判据是 provider_think_capable() ——
 *   它同时覆盖 NONE（明确不可调）与 **UNKNOWN（未查证）**。
 *   2026-10-25 之前这里判的是 `p->think == PROVIDER_THINK_NONE`，
 *   加了 UNKNOWN 那一档之后，这种写法会让"未查证"的家**莫名其妙多出一个按钮**，
 *   点下去却什么都不发 —— 所以两处判据统一改成能力函数。
 *   离线演示与豆包都没设这个字段，天然落进这一支）。
 *   这与设置屏那条"不锁、只在状态行说明"是**两个不同的取舍**，理由是
 *   场景不同：设置行是常驻的，锁死档位会让用户切走服务商后改不回来；
 *   而对话页这个钮贴在"这一次对话"上，那家没有思考旋钮时画一个
 *   "点了只改配置、对当下毫无效果"的键，比不画更糟。
 *   档位本身仍然存在 config 里，切到支持的服务商就会出现 —— 不锁值。 */
#define CHAT_BTN_TLVL_W 116.0f
#define CHAT_BTN_TLVL_H 19.0f
static const Rect CHAT_BTN_TLVL = { 48.0f, 3.0f,
                                    CHAT_BTN_TLVL_W, CHAT_BTN_TLVL_H, 0 };

/* ── 上下文用量环 ─────────────────────────────────────────────────
 * 画在底屏内容区右上角：输入框右端（x278）之外、页眉（y24）之下。
 * 外 13 内 9 —— 环带 4px，在 320×240 上是"看得见又不抢戏"的尺寸；
 * 再细（2~3px）真机上会被行里的字吃掉。
 *
 * 点击弹窗。命中区比视觉大 4px（30×30）—— 手指点 26px 的目标太苛，
 * 而旁边就是输入框右端，误触的代价是"弹了个窗"，可接受。
 *
 * ★ 只在**真的会走 chatapi 请求体**的时候画：离线演示和豆包都不经过
 *   build_request（一个本地剧本、一个自己的 samantha 接口），
 *   chat_ctx_estimate / chat_last_request_len 对它们没有意义。
 *   画一个环告诉演示用户"你用了 0 字节上下文"是撒谎。 */
/* ★ 2026-12-28：环改画在**下屏页眉右侧**（选项格）。
 *   旧坐标 (296,66) 属于旧的"输入框视图"，而那条路在 0.99.25 改版后
 *   已经走不到了 —— 环画不出来也点不到（用户："那个环到底在哪？"）。
 *   现在：页眉上一枚 10/6 的小环 + 左侧百分比，整块 70×24 都能点。 */
#define CTX_RING_CX   293.0f
#define CTX_RING_CY    12.0f
#define CTX_RING_R_OUT 10.0f
#define CTX_RING_R_IN   6.0f
static const Rect CTX_RING_HIT = { 240.0f, 0.0f, 70.0f, 24.0f, 0 };

/* 输入区右端。环占着 x281..311，所以折行宽从 300 收到 268
 * （x10..278）。少 32px ≈ 2 个全角字，换来环不压字。 */
#define CHAT_INPUT_W 268.0f

/* ── 上下文弹窗（模态）───────────────────────────────────────────
 * 开着的时候键位全归弹窗（chat_handle 里吞），关闭只有两条路：
 * 点「返回」钮或按 B。形状照 sc_settings.c 的密码门弹窗 ——
 * 320×240 上"留边的对话框"会露出被盖住内容的半列字，
 * 整块盖住内容区才干净（2026-10-16 定下的规矩）。 */
static bool g_ctx_open;
static const Rect CTX_POP_BTN = { 170.0f, 150.0f, 110.0f, 34.0f, 0 };
/* ★ 2026-12-10：压缩按钮（用户要的"一键压缩上下文"）。
 *   和「关闭」并排：30..140 + 170..280，两边留 30/40 的白，在 320 宽下居中。 */
static const Rect CTX_CMP_BTN = { 30.0f, 150.0f, 110.0f, 34.0f, 0 };

static char g_provider[24];   /* key.txt 里指定的服务商；空 = 用配置/默认 */
static char g_model[48];      /* 同理，指定模型；空 = 用那家的默认 */
static bool g_have_key;

/* 动作结果缓冲在 app.c（app_act_result_store / _get / _clear）——
 * 写入方是确认屏、读取方是对话屏，分处两个文件，中间只走那一个入口，
 * "读一次就清掉"这个约定才不会漏。
 * 它解决的是：动作机制原本单向（模型 → 动作 → 显示给用户），
 * 模型拿不到自己动作的结果，于是只读类动作没有意义。 */

/* 前向声明：do_real_send 里"未知动作回灌 + 续跑"要用到后面这两个
 * （定义在 §动作续跑 一节）。放这儿是因为 do_real_send 在上面。 */
static void auto_continue(void);
static void push_act_event(void);

/* 豆包服务端给的会话 id；空串 = 下一次让服务端新建。
 *
 * 为什么必须持久化到文件：它和对话正文是**一对**，但存在两个地方
 * （正文在 chat.json，这里在 chat_conv.txt）。如果 id 丢了而正文还在，
 * 重开机后看起来"接着聊"，豆包那边其实已经开新会话了 —— 这正是
 * 修复前那个症状的来源。所以 save_history 保存正文时必须一起存它。 */
static char g_conv_id[32];

#define CONV_PATH "sdmc:/3ds/aiconsole/chat_conv.txt"

/* ---- 按任务分开存（2026-10-24 用户要求）----
 *
 * 用户原话：「我现在选择新项目后，上屏的页面没有变化，没有进入新项目的空间。
 * 同理，当我打开新项目的时候，也要看到那个项目之前做的内容。」
 *
 * 根因：切换任务只改 provider/model，而**对话历史一直是一份全局 chat.json**，
 * 会话 id 也只有一个 chat_conv.txt。于是换项目之后上屏毫无变化，
 * 两个项目的对话混在同一条时间线上。
 *
 * 判据：只按 `projects_active()` 下标分文件（见 chatlog.c 里为什么用序号
 * 不用名字）。
 *
 * ★ 为什么**不**做"单任务时用老路径 chat.json"的兼容（2026-10-24 改口）：
 *   我第一版就是这么写的，想着老用户只有一个任务，直接沿用老文件最省事。
 *   但它有个必然踩到的坑 —— 用户从两个任务删回到一个时，槽突然从 p1
 *   变回"老路径"，那个任务的历史**当场消失**（chat_p0.json 还在，只是没人读了）。
 *   "删掉一个项目，剩下的项目对话全没了"这种 bug 比升级兼容难解释得多。
 *
 *   改成**一律按任务号**取槽，老数据由 chatlog.c 的 migrate_default_to_p0()
 *   在第一次用到 p0 时搬过去 —— 兼容只在一个地方做，不散在判据里。
 */
static void proj_slot(char *out, size_t n)
{
    snprintf(out, n, "p%d", projects_active());
}

/* 会话 id 的文件路径也跟着任务走 —— 正文分开了 id 却共用一份，
 * 就会出现"这个项目的对话接着上一个项目的服务端会话"，
 * 而豆包那边直接答非所问（它记得的是另一个项目的事）。 */
static void conv_path(char *out, size_t n)
{
    char slot[16];

    proj_slot(slot, sizeof slot);
    if (!slot[0])
        snprintf(out, n, "%s", CONV_PATH);   /* 兜底：不该发生 */
    else
        snprintf(out, n, "sdmc:/3ds/aiconsole/chat_conv_%s.txt", slot);
}

/* 切任务后让上屏立刻换成新任务的历史。
 *
 * 由 sc_dock.c 的 apply_project() 调用（它切完 provider/model 之后）。
 * 不在这里判"现在是不是对话屏"：调用方在切任务时一定在对话屏的项目格里，
 * 而"不在对话屏"时做这件事也无害（只是把消息表重建了一遍）。
 *
 * ⚠️ 必须连 g_conv_id 一起重读：只换正文不换 id，续聊会接到上一个任务的
 *   服务端会话上去，症状是"新任务里 AI 莫名其妙记得旧任务的事"。 */
static void save_conv_id(void)
{
    FILE *f;

    if (!g_conv_id[0])
        return;                 /* 还没会话 id，别把空文件留在卡上 */
    char path[96];
    conv_path(path, sizeof path);
    f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "%s\n", g_conv_id);
    fclose(f);
}

static void load_conv_id(void)
{
    char path[96];
    conv_path(path, sizeof path);
    FILE *f = fopen(path, "rb");

    g_conv_id[0] = '\0';
    if (!f)
        return;
    if (!fgets(g_conv_id, sizeof g_conv_id, f))
        g_conv_id[0] = '\0';
    fclose(f);
    /* fgets 会连换行一起读进来；下面统一截断到首个空白 */
    for (int i = 0; g_conv_id[i]; ++i) {
        if (g_conv_id[i] == '\n' || g_conv_id[i] == '\r' ||
            g_conv_id[i] == ' ' || g_conv_id[i] == '\t') {
            g_conv_id[i] = '\0';
            break;
        }
    }
}

static bool g_pending;              /* 下一帧要真的发请求 */
static int  g_pending_slot;         /* 占位消息的下标，回来后原地替换 */
static char g_pending_text[CHAT_TEXT];

/* ★ 2026-10-29：AI 主动提问（动作 ask）。
 * 收到就**把下屏切成选项页**，用户点一项 → 该项文本填进输入框（不自动发送）。
 * 为什么不自动发送：模型提问也可能问歪，自动发等于模型自己跟自己对话，
 * 用户连"我到底回了什么"都看不见。 */
static char g_ask_q[160];
static char g_ask_opts[128];       /* 用 | 分隔 */
static int  g_ask_sel;

static const char *ask_opt(int i);       /* 前向声明（实现在 render_ask 附近） */
static int         ask_opt_count(void);
static void        ask_choose(int i);
static void        ask_to_keyboard(void);
static Rect        ask_btn_rect(int i);

/* ★ 2026-12-04：连续自动续跑的轮数。
 * 动作 → 续跑 → 模型又发一个动作 → 再续跑……这条链子理论上能一直转，
 * 而每一次都还要用户点一次"允许"，所以真跑飞的概率不高；
 * 但这个计数器是**兜底**的：服务器抽风（比如每轮都回同一个动作）
 * 时，没有它就是一串无声的请求，用户只看到电量和流量在掉。
 * 用户自己发一句话就清零（那代表一轮新任务开始）。 */
static int g_auto_seq;

/* ★ 翻译模式：**不新开屏**，只给对话屏加一个模式位。
 * 翻译要的输入法、语音、多轮、滚动、错误提示对话屏全有，
 * 复制一份等于把同样的问题写两遍。这里只在**发出去之前**包一层指令，
 * 界面显示的仍是用户原文。 */
static bool g_translate;

void chat_set_translate(int on)
{
    g_translate = (on != 0);
    app_note("chat: translate mode = %d", (int)g_translate);
}

/* --------------------------------------------------------------------------
 * 语音输入状态
 *
 * 三态机，刻意做成"录完 → 画一帧 → 再发请求"的**两帧拆法**：
 * 和 do_send 同款理由 —— 识别是阻塞在网络上的（几秒），
 * 如果在按下的那一帧直接发，用户看到的是"点了一下，屏冻住几秒"，
 * 根本不知道发生了什么。
 *
 *   g_rec      正在录。每帧 pump 一次把采样搬进来（非阻塞）
 *   g_zl_prev  ZL 上一帧的状态，用来找按下/松开的边沿（PTT）
 *   g_touch_arm 语音按钮这一轮是不是"正录着"（触摸是点两下，不是按住）
 *   g_asr_armed 已经录完，下一帧真的发识别请求
 *
 * ⚠️ g_asr_armed 与 g_pending（发对话）**不会同时为真**：
 * 语音结束的这一帧用户还可能按 A，但 g_pending 要等下一帧才成立，
 * 而 do_asr 也在下一帧 —— 两条路各自一帧，不会缠在一起。
 * 真撞上了就是"这条语音晚一轮发"，不是错乱。 */
static bool g_rec;
static bool g_zl_prev;
static bool g_touch_arm;
static bool g_asr_armed;

/* --------------------------------------------------------------------------
 * M6 流式上屏状态
 *
 * 这一组只有 do_real_send 的流式路径会碰，做成文件级是为了让回调能看见：
 *   g_live_slot   当前正在被"边收边改"的那条消息（占位槽）
 *   g_live_len    这条消息已有多少字节（增量接在后面，不做 O(n²) 的拼接）
 *   g_live_count  本帧区间内已收的 token 数（节流用）
 *   g_live_tick   上次刷屏时的系统 tick（节流用）
 * ----------------------------------------------------------------------- */
static int  g_live_slot = -1;
static size_t g_live_len;

/* ★ 流式期间用户按了 [B]：请求立刻停，已收到的部分保留。
 *
 * 为什么只能在这儿轮询按键：流式整个阻塞在 chat_completion_stream 里，
 * 主循环停摆（只有 live_flush 被回调周期性地调一下）。所以"停下"的
 * 入口只能在 live_flush 里读一次键 —— 而且这一下由我们**吃掉**，
 * 主循环之后不会再看到它（正好：不会误触 B = 回主页）。
 *
 * 传输层的通路是现成的：on_delta 返回 false → dc.stop → sink 返回 0
 * → curl 断开 → chatapi 把"叫停"当成功（收多少算多少），见 chatapi.c
 * 里 sink_sse 的 return 0。这里只负责把那个 false 喂出去。 */
static bool g_live_cancel;
static bool g_think_oom_note;     /* 思考缓冲 OOM 只报一次（2026-12-27） */
static u64  g_live_tick;
static int  g_live_count;
static int  g_live_trace;       /* 已记了几条长度轨迹 */
static int  g_live_snap;        /* 已按进度存了几张图 */
static int  g_send_seq;         /* 本次开机第几次发送（多轮时给截图分轮次） */
static bool g_action_ready;     /* 这条回复里带了动作，画完就去推确认屏 */

/* 长度轨迹：每涨 LIVE_TRACE_STEP 字节往 status.txt 记一条。
 * 这是"回复是一点一点长出来的"最直接的证据 —— 比截图稳，见 on_delta。 */
#define LIVE_TRACE_N    8
#define LIVE_TRACE_STEP 64

/* 进度取证：每涨 LIVE_SNAP_STEP 字节存一张截图，最多 LIVE_SNAP_N 张。 */
#define LIVE_SNAP_N     4
#define LIVE_SNAP_STEP  128

/* 节流阈值：任一满足就刷一次。
 * 24 个 token ≈ 一行左右；60ms 在 3DS 上是 1000/60≈16.7ms 一帧，
 * 也就是"每三四帧刷新一次"。再密就是白烧 CPU（整屏重画不便宜）。 */
#define CHAT_LIVE_MS     60
#define CHAT_LIVE_TOKENS 24

/* 快捷短语：按 SELECT 轮换着填进输入框。
 * 别看功能小 —— 它是「不用键盘也能把消息发出去」的唯一通道，
 * 自动化验收（H 趟）就靠它，没配外设的真机用户也靠它。
 *
 * 内容从 shared/phrases.c 读（卡上的 phrases.txt），不再编译期写死：
 * 把唯一通道钉死在我拍脑袋想的四句话上，是不合理的。
 * 按 R 改当前这条（见 edit_phrase）。 */
static int g_qp;            /* 下一次 SELECT 填第几条 */
static int g_qp_last = -1;  /* 上一次真的填了第几条（R 改的就是它） */

static int  push_msg(MsgKind kind, const char *text, bool in_ctx);
static void edit_phrase(void);
static void export_history(void);
static const ProviderDef *chat_provider(void);
static bool chat_offline(void);
static bool chat_ready(void);

/* ---- 底部锚定 ----
 * 滚动按「条」算的旧办法对长回复失效：一条 10 行的消息会把
 * 预算撑爆，最新的尾巴被屏幕底边裁掉（实测第一条真回复就这样）。
 * 改成从最新往回数行，数到放不下为止 —— 最新一条永远整条可见。 */

#define CHAT_LINES_BUDGET \
    (((W_TOP_CONTENT_B - text_line_h()) - W_TOP_CONTENT_Y) / text_line_h())

/* ---- 思考块的展开状态 ----
 * -1 = 全都收着。默认**收着**：展开的话一段思考会把整屏吃掉，
 * 用户反而看不到它最后给的答案是啥。要看得自己点开。 */
/* ★ 2026-12-27 第二轮：g_think_open = 思考**阅读浮层**正开着的那一条（-1=关）。 */
static int  g_think_open = -1;
/* 流式期间"正在收思考" —— 顶屏底部的小窗靠它显示（见 think_win_render）。 */
static bool g_live_thinking;

/* ★★ 2026-12-27 第二轮：思考改成顶屏上的两个**浮层**，不再内联进消息流。
 *
 *   用户真机反馈：思考流得很快时那块字一下把整屏占满，然后整屏开始往下滚。
 *   现在：
 *     · 正在思考 → 顶屏底部一个**固定高度的小窗**（think_win_render）：
 *       标题 + 一行正在想的最新尾巴，高度恒为 2 行、不参与消息排版 ——
 *       写多长都不会把内容顶走、也不会触发滚动；
 *     · 用户点下屏页眉的「思考」钮 → 展开**整块阅读浮层**（think_view_render）：
 *       完整思考，↑↓ / 摇杆翻看，再点一次或 B 收起。
 *   消息流里只留一行折叠标题（"思考过程（N 字）▶"）。 */
#define THINK_WIN_X    10.0f
#define THINK_WIN_W    ((float)R_TOP_W - 20.0f)

#define THINK_VIEW_X   6.0f
#define THINK_VIEW_Y   ((float)W_TOP_CONTENT_Y)
#define THINK_VIEW_W   ((float)R_TOP_W - 12.0f)
#define THINK_VIEW_H   ((float)(W_TOP_CONTENT_B - W_TOP_CONTENT_Y))
#define THINK_BODY_X   (THINK_VIEW_X + 8.0f)
#define THINK_BODY_W   (THINK_VIEW_W - 16.0f)

static size_t g_think_off;      /* 浮层顶行的起始字节（始终落在 UTF-8 边界、行首） */
static bool   g_think_follow;   /* 浮层跟着流式思考的尾巴走（用户没往上翻时） */

static const char *kind_badge(MsgKind k)
{
    switch (k) {
        case MSG_ME:     return S(S0097);
        case MSG_AI:     return "AI";
        case MSG_ACTION: return S(S0098);
        case MSG_CODE:   return "";
        default:         return S(S0099);
    }
}

/* ★★ 2026-12-20：HTML 代码框的「运行」按钮状态 —— 见 render_top /
 *   body_code_card / chat_run_btn_draw。只在头行**完整落在阅读区里**时
 *   g_run_shown 为真（render_top 每帧先清、画到那一行再置）。 */
static bool g_run_shown;
/* 2026-12-27：本帧阅读区里可见的「带代码的消息」下标（卡片或 ``` 围栏），
 * 供下屏页眉的「展开/收起」按钮用；-1 = 没有。每帧 render_top 复位。 */
static int  g_code_vis = -1;
static char g_run_label[80];
static char g_run_path[200];

static const char *run_btn_text(void)
{
    static char buf[32];

    snprintf(buf, sizeof buf, "▶ %s", S(S1035));
    return buf;
}

/* 一条消息的"头行"：`[我] 正文`。
 *
 * 数行走的也是它（msg_layout 里先 probe 一遍再画一遍），
 * 所以头行改短不会让高度算错——两边走的是同一个函数。
 *
 * 时间戳不再画在这里。人看自己的对话不需要每条都标几点几分，
 * 而且 `[我] 14:03 正文` 这种开头会被误读成"回复带着时间"。
 * ts 仍然存在 g_msgs 里，聊天记录文件照旧带时间。 */
/* ★ 2026-12-08：原来的 msg_head() 把「badge + 全文」拼成一整串交给折行，
 * 表格/代码因此完全没有机会被单独排版。现在正文走 body_layout()，
 * badge 也由它按段决定是跟第一段同排还是单独一行 —— 这个函数没有调用点了。 */

static RColor kind_color(MsgKind k)
{
    switch (k) {
        case MSG_ME:     return w_c(C_SLOT_ACC_DK);
        case MSG_AI:     return w_c(C_SLOT_FG);
        case MSG_ACTION: return w_c(C_SLOT_ACCENT);
        case MSG_CODE:   return w_c(C_SLOT_FG);
        default:         return w_c(C_SLOT_MUTED);
    }
}

/* 左侧类别色带（与设置屏那条色带同一套语言：颜色 = 这是哪一类东西） */
static RColor kind_bar(MsgKind k)
{
    switch (k) {
        case MSG_ME:     return w_c(C_SLOT_ACCENT);
        case MSG_AI:     return w_c(C_SLOT_LINE);
        case MSG_ACTION: return w_c(C_SLOT_ACCENT);
        case MSG_CODE:   return w_c(C_SLOT_ACCENT);
        default:         return w_c(C_SLOT_FAINT);
    }
}

/* ---- 思考内容动态缓冲（2026-12-27）--------------------------------------- */
static const char *msg_think(int i)
{
    return g_msgs[i].think ? g_msgs[i].think : "";
}

static void msg_think_clear(int i)
{
    if (g_msgs[i].think)
        free(g_msgs[i].think);
    g_msgs[i].think     = NULL;
    g_msgs[i].think_cap = 0;
    g_msgs[i].think_len = 0;
}

/* 追加 n 字节。返回 false = 内存不足（原文保持不动）。 */
static bool msg_think_append(int i, const char *p, size_t n)
{
    size_t need = g_msgs[i].think_len + n + 1;

    if (n == 0)
        return true;
    if (need > g_msgs[i].think_cap) {
        size_t nc = g_msgs[i].think_cap ? g_msgs[i].think_cap : 4096;
        char  *np;

        while (nc < need)
            nc *= 2;
        np = (char *)realloc(g_msgs[i].think, nc);
        if (!np)
            return false;
        g_msgs[i].think     = np;
        g_msgs[i].think_cap = nc;
    }
    memcpy(g_msgs[i].think + g_msgs[i].think_len, p, n);
    g_msgs[i].think_len += n;
    g_msgs[i].think[g_msgs[i].think_len] = '\0';
    return true;
}

static void msg_think_set(int i, const char *p)
{
    msg_think_clear(i);
    if (p && p[0])
        msg_think_append(i, p, strlen(p));
}

static bool think_is_open(int i)
{
    return g_msgs[i].think_len && i == g_think_open;
}

/* 消息流里要不要画那行折叠标题。流式收思考期间**不画** —— 这段时间由
 * 底部小窗负责（标题里的字数每个 token 都在变，画进流里会让排版跟着抖）。 */
static bool think_header_shown(int i)
{
    if (!g_msgs[i].think_len)
        return false;
    if (i == g_live_slot && g_live_thinking)
        return false;
    return true;
}

/* 浮层正文区的上下沿（跟字号缩放走）与可见行数。 */
static float think_body_y(void)
{
    return THINK_VIEW_Y + (float)text_line_h() + 6.0f;
}

static float think_body_b(void)
{
    return THINK_VIEW_Y + THINK_VIEW_H - (float)text_line_h() - 4.0f;
}

static int think_view_rows(void)
{
    int r = (int)((think_body_b() - think_body_y()) / (float)text_line_h());

    return r < 1 ? 1 : r;
}

/* 取一段能塞进 maxw 的**尾部**（前缀…）。单行，给"正在思考"小窗用。 */
static void think_tail_fit(const char *s, float maxw, char *out, size_t cap)
{
    size_t len = strlen(s), i = len;
    float  w = 0.0f;
    const float ell = (float)text_width("…");

    while (i > 0) {
        size_t p = i - 1;
        char   cp[8];
        int    n;
        float  cw;

        while (p > 0 && ((unsigned char)s[p] & 0xC0) == 0x80)
            --p;
        n = (int)(i - p);
        if (n > 7) n = 7;
        memcpy(cp, s + p, (size_t)n);
        cp[n] = '\0';
        cw = (float)text_width(cp);
        if (w + cw + ell > maxw)
            break;
        w += cw;
        i = p;
    }
    if (i == 0)
        snprintf(out, cap, "%s", s);
    else
        snprintf(out, cap, "…%s", s + i);
}

/* 从 s 起按宽 max_w 折行：跳过末尾前 rows 行，返回尾部窗口起点的字节偏移。
 * 一趟扫完（环形记最近 rows 个行首），长思考也只 O(n)。 */
static size_t think_tail_off(const char *s, int max_w, int rows)
{
    size_t ring[12];
    int    ri = 0;
    size_t pos = 0;

    if (rows > 10) rows = 10;
    if (rows < 1)  rows = 1;
    while (s[pos]) {
        size_t nb;

        ring[ri % 11] = pos;
        ++ri;
        nb = text_next_line_bytes(s + pos, max_w);
        if (!nb)
            break;
        pos += nb;
    }
    if (ri <= rows)
        return 0;
    return ring[(ri - rows) % 11];
}

/* off 之前那一行的起点（off 必须是行首）。 */
static size_t think_prev_line(const char *s, int max_w, size_t off)
{
    size_t pos = 0, prev = 0;

    while (pos < off && s[pos]) {
        size_t nb = text_next_line_bytes(s + pos, max_w);

        if (!nb || pos + nb >= off)
            break;
        prev = pos + nb;
        pos  = prev;
    }
    return prev;
}

/* 从 s 抄出至多 rows 行的内容（UTF-8 边界）到 out；返回抄出的字节数。
 * 浮层每帧只排这一小段 —— 思考可能有几十 KB，整串交给 w_wrap 会每帧把
 * 全部字都走一遍，3DS 上就是肉眼可见的卡。 */
static size_t think_slice(const char *s, int max_w, int rows, char *out, size_t cap)
{
    size_t len = strlen(s), pos = 0;

    for (int k = 0; k < rows && pos < len; ++k) {
        size_t nb = text_next_line_bytes(s + pos, max_w);

        if (!nb)
            break;
        pos += nb;
    }
    if (pos > cap - 1) {
        pos = cap - 1;
        while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80)
            --pos;
    }
    memcpy(out, s, pos);
    out[pos] = '\0';
    return pos;
}

/* 流式思考又长了：浮层正跟着尾巴时，把窗口往前挪到"刚好装下最后几行"。 */
static void think_view_follow(void)
{
    int i = g_think_open;
    const char *s;
    int w = (int)THINK_BODY_W, rows = think_view_rows();

    if (!g_think_follow || i < 0 || i >= g_count)
        return;
    s = msg_think(i);
    for (;;) {
        const char *q = s + g_think_off;
        size_t nb;

        if (!q[0] || text_line_count(q, w) <= rows)
            break;
        nb = text_next_line_bytes(q, w);
        if (!nb)
            break;
        g_think_off += nb;
    }
}

static void think_view_open(int i, bool live)
{
    g_think_open = i;
    if (live) {
        g_think_off    = think_tail_off(msg_think(i), (int)THINK_BODY_W, think_view_rows());
        g_think_follow = true;
    } else {
        g_think_off    = 0;
        g_think_follow = false;
    }
    app_note("think: view open #%d (%d B live=%d)", i, (int)g_msgs[i].think_len, (int)live);
}

static void think_view_close(void)
{
    if (g_think_open < 0)
        return;
    app_note("think: view close #%d", g_think_open);
    g_think_open   = -1;
    g_think_follow = false;
    g_think_off    = 0;
}

/* 浮层滚一行：dir > 0 = 往下（更后面），dir < 0 = 往上（更早）。 */
static void think_view_scroll(int dir)
{
    int i = g_think_open;
    const char *s;
    size_t len, off;
    int w = (int)THINK_BODY_W;

    if (i < 0 || i >= g_count)
        return;
    s = msg_think(i);
    len = strlen(s);
    if (!len)
        return;
    off = g_think_off;
    if (off > len)
        off = len;
    while (off > 0 && ((unsigned char)s[off] & 0xC0) == 0x80)
        --off;

    if (dir > 0) {
        size_t nb = text_next_line_bytes(s + off, w);

        if (!nb)
            return;
        off += nb;
        if (off > len)
            off = len;
        g_think_off = off;
        g_think_follow = (text_line_count(s + off, w) <= think_view_rows());
    } else {
        if (off == 0)
            return;
        g_think_off    = think_prev_line(s, w, off);
        g_think_follow = false;
    }
}

/* 正在思考的小窗：固定在内容区底部，**不随消息排版**（永远两行高）。 */
static void think_win_render(void)
{
    const char *s;
    char   title[96], tail[128];
    int    lh = text_line_h();
    float  h  = (float)(lh * 2 + 8);
    float  y0 = (float)W_TOP_CONTENT_B - h - 4.0f;
    Rect   box = { THINK_WIN_X, y0, THINK_WIN_W, h, 0 };
    float  tx = THINK_WIN_X + 6.0f, tw = THINK_WIN_W - 12.0f;

    if (g_live_slot < 0 || g_live_slot >= g_count)
        return;
    s = msg_think(g_live_slot);
    if (!s[0])
        return;
    w_panel(&box, w_c(C_SLOT_ACC_LT), w_c(C_SLOT_ACCENT));
    snprintf(title, sizeof title, "正在思考… %d 字 · 点[思考]看完整",
             (int)g_msgs[g_live_slot].think_len);
    w_line(tx, y0 + 4.0f, tw, title, w_c(C_SLOT_ACC_DK));
    think_tail_fit(s, tw, tail, sizeof tail);
    w_line(tx, y0 + 4.0f + (float)lh, tw, tail, w_c(C_SLOT_FG));
}

/* 点开后的阅读浮层：完整思考，按行滚动。 */
static void think_view_render(void)
{
    int i = g_think_open;
    const char *s;
    char title[80], mark[16], buf[1024];
    float by = think_body_y(), bb = think_body_b();
    Rect box = { THINK_VIEW_X, THINK_VIEW_Y, THINK_VIEW_W, THINK_VIEW_H, 0 };
    int  rows = think_view_rows(), w = (int)THINK_BODY_W;
    size_t len, off, got;

    if (i < 0 || i >= g_count)
        return;
    s = msg_think(i);
    len = strlen(s);
    if (!len)
        return;
    off = g_think_off;
    if (off > len)
        off = len;
    while (off > 0 && ((unsigned char)s[off] & 0xC0) == 0x80)
        --off;
    g_think_off = off;

    w_panel(&box, w_c(C_SLOT_PANEL), w_c(C_SLOT_ACCENT));

    snprintf(title, sizeof title, "思考过程 · %d 字", (int)g_msgs[i].think_len);
    r_text(&(Rect){ THINK_VIEW_X + 8.0f, THINK_VIEW_Y + 3.0f, THINK_BODY_W - 72.0f,
                    (float)text_line_h(), 0 }, title, w_c(C_SLOT_ACC_DK));
    r_text(&(Rect){ THINK_VIEW_X + THINK_VIEW_W - 72.0f, THINK_VIEW_Y + 3.0f, 64.0f,
                    (float)text_line_h(), 0 }, "[B] 收起", w_c(C_SLOT_FAINT));

    r_clip_push(&(Rect){ THINK_VIEW_X + 2.0f, by, THINK_VIEW_W - 4.0f, bb - by, 0 });
    got = think_slice(s + off, w, rows, buf, sizeof buf);
    if (got)
        w_wrap(THINK_BODY_X, by, THINK_BODY_W, buf, w_c(C_SLOT_FG), text_line_h());
    r_clip_pop();

    /* 底部一行：操作提示 + 上下还有没有更多 */
    w_line(THINK_VIEW_X + 8.0f, bb + 3.0f, THINK_BODY_W - 44.0f,
           "[↑↓ / 摇杆] 翻看", w_c(C_SLOT_MUTED));
    mark[0] = '\0';
    if (off > 0)
        snprintf(mark + strlen(mark), sizeof mark - strlen(mark), "↑");
    if (off + got < len)
        snprintf(mark + strlen(mark), sizeof mark - strlen(mark), "↓");
    if (mark[0])
        r_text(&(Rect){ THINK_VIEW_X + THINK_VIEW_W - 40.0f, bb + 3.0f, 32.0f,
                        (float)text_line_h(), 0 }, mark, w_c(C_SLOT_ACC_DK));
}

static int wrap_count(float *y, float x, float w, const char *s,
                      RColor c, bool draw)
{
    int n = text_line_count(s, (int)w);

    if (n < 1)
        n = 1;
    if (draw)
        *y = w_wrap(x, *y, w, s, c, text_line_h());
    return n;
}

/* ★★ 一条消息怎么画、占几行 —— **只有一个地方说了算**。
 *
 * 早先是 msg_lines() 自己拼一遍 "%s %s"、render_top() 再拼一遍。
 * 那两处在加了思考块之后必然漂移：一处算了块的高度、一处没算，
 * 表现就是"最后一条被切掉一半"或者"下面空出一大块" ——
 * 而这两种在截图上都像是"正常的排版"。
 *
 * 现在绘制与数行走同一个函数（draw=false 只数不画），
 * 于是"屏幕上看到的"和"滚动预算算的"**不可能**对不上。 */
/* ==========================================================================
 * 正文分段排版：代码块 / 表格 / 普通文本（2026-12-08）
 *
 * 用户原话：「如果对话生成代码或表格，可以详细的表达出来，就像现在这种
 * 软件一样，那生成表格了直接给你看。」
 *
 * 在此之前，整条消息是 **badge + 全文拼成一串** 交给 w_wrap 折行 ——
 * 表格会被拆成一堆竖线，代码块和正文长得一模一样。模型越是认真画表，
 * 屏幕上越像乱码；用户看到的是"AI 乱码了"，而不是"它给了张表"。
 *
 * ── 三条硬约束（违反任何一条都会让滚动错位） ──
 *  1. **数行与绘制必须是同一套解析**，draw 只控制"画不画"；
 *  2. 每一段的高度都必须是 text_line_h() 的整数倍 ——
 *     调用方用 lines*line_h 累加 y，差 1px 也会越积越歪；
 *  3. 解析必须容忍**半截输入**（流式还在吐字）：围栏没闭合、
 *     表格只有一行时，一律退回普通文本，不能画出半个格子。
 * ----------------------------------------------------------------------- */

#define BODY_TBL_MAXCOL  5      /* 再多列在 400px 上就只剩竖线了 */
#define BODY_CELL_MAX    80     /* 单元格取样上限（字节） */

/* 一行的结束位置（不含 '\n'） */
static const char *ln_end(const char *p)
{
    while (*p && *p != '\n')
        ++p;
    return p;
}

/* 这一行是不是代码围栏（```，允许后面跟语言名） */
static bool is_fence(const char *s, const char *e)
{
    return (e - s) >= 3 && s[0] == '`' && s[1] == '`' && s[2] == '`';
}

/* 这一行里有没有竖线（表格的基本特征） */
static bool has_pipe(const char *s, const char *e)
{
    for (const char *q = s; q < e; ++q)
        if (*q == '|')
            return true;
    return false;
}

/* 是不是表格的分隔行（|---|---|，可带 : 对齐符）。
 * **必须至少有一个 '-'** —— 否则 "| a |" 这种单行也会被当成表格。 */
static bool is_tbl_sep(const char *s, const char *e)
{
    bool dash = false;

    for (const char *q = s; q < e; ++q) {
        if (*q == '-')                 dash = true;
        else if (*q == '|' || *q == ':' || *q == ' ' || *q == '\t') ;
        else                           return false;
    }
    return dash;
}

/* 取第 idx 个单元格（去掉首尾空白）。返回 false = 没有这一格。
 * 行尾那个空段不算一格 —— "| a | b |" 是两列，不是三列。 */
static bool tbl_cell(const char *s, const char *e, int idx,
                     const char **out, size_t *olen)
{
    const char *q = s;
    const char *cell;
    int cur = 0;

    while (q < e && (*q == ' ' || *q == '\t'))
        ++q;
    if (q < e && *q == '|')
        ++q;

    cell = q;
    for (; q <= e; ++q) {
        if (q < e && *q != '|')
            continue;
        if (q == e && cell >= e)
            return false;              /* 行尾空段 */
        if (cur == idx) {
            const char *a = cell, *b = q;

            while (a < b && (*a == ' ' || *a == '\t')) ++a;
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) --b;
            *out  = a;
            *olen = (size_t)(b - a);
            return true;
        }
        ++cur;
        cell = q + 1;
    }
    return false;
}

static int tbl_ncol(const char *s, const char *e)
{
    int n = 0;
    const char *c;
    size_t l;

    while (tbl_cell(s, e, n, &c, &l))
        ++n;
    return n;
}

/* 单元格取样到 NUL 结尾的小缓冲，供 text_width / r_text 用。 */
static void cell_copy(const char *c, size_t l, char *out, size_t cap)
{
    if (l > cap - 1)
        l = cap - 1;
    memcpy(out, c, l);
    out[l] = '\0';
}

/* 画一块代码（围栏之间）。max_show>0 表示只显示前 max_show 个折行、
 * 其余只计数不画（折叠态）；*hidden 回收被藏起来的行数。
 * 返回**实际画出的**行数，y_out 也按画出的推进 —— 数/画/高度三者同源。 */
static int body_code_ex(const char *p, const char *end,
                        float x, float y_in, float w, bool draw,
                        int max_show, float *y_out, int *hidden)
{
    const int lh = text_line_h();
    float y = y_in;
    int   shown = 0, total = 0;

    while (p < end) {
        const char *e = ln_end(p);
        static char tmp[CHAT_AITXT + 8];
        size_t n = (size_t)(e - p);

        if (n >= sizeof tmp)
            n = sizeof tmp - 1;
        memcpy(tmp, p, n);
        tmp[n] = '\0';

        int sub = text_line_count(tmp, (int)(w - 10.0f));

        if (sub < 1)
            sub = 1;
        total += sub;

        if (max_show <= 0 || shown < max_show) {
            if (draw) {
                float y1 = y + (float)(sub * lh);

                if (y1 > (float)W_TOP_CONTENT_Y &&
                    y < (float)W_TOP_CONTENT_B) {
                    r_rect(&(Rect){ x, y, w, (float)(sub * lh), 0 }, w_c(C_SLOT_PANEL));
                    r_rect(&(Rect){ x, y, 2.0f, (float)(sub * lh), 0 }, w_c(C_SLOT_ACCENT));
                    w_wrap(x + 8.0f, y, w - 10.0f, tmp, w_c(C_SLOT_FG), lh);
                }
            }
            y += (float)(sub * lh);
            shown += sub;
        }

        p = e;
        if (*p == '\n')
            ++p;
    }

    if (hidden)
        *hidden = (max_show > 0 && total > shown) ? (total - shown) : 0;
    if (y_out)
        *y_out = y;
    return shown;
}

static int body_code(const char *p, const char *end,
                     float x, float y_in, float w, bool draw, float *y_out)
{
    return body_code_ex(p, end, x, y_in, w, draw, 0, y_out, NULL);
}

/* 画一张表格（表头 + 数据行，分隔行不占高度）。返回占用行数。
 *
 * 列宽策略：先按内容算自然宽度，总和超过 w 就按比例压缩下限到 26px ——
 * 宁可每格裁掉尾巴，也不要横向滚动（3DS 上根本没有横向滚动这回事）。 */
static int body_table(const char *start, const char *end,
                      float x, float y_in, float w, bool draw, float *y_out)
{
    const int lh = text_line_h();
    int   cw[BODY_TBL_MAXCOL] = { 0 };
    int   ncol = 0;
    int   nrow = 0;
    float y = y_in;
    int   lines = 0;
    const char *p;

    /* 第一行定列数。列太多就交给调用方按普通文本画。 */
    {
        const char *e = ln_end(start);

        ncol = tbl_ncol(start, e);
        if (ncol > BODY_TBL_MAXCOL || ncol < 2)
            return -1;
    }

    /* 扫一遍：行数 + 每列自然宽度 */
    for (p = start; p < end; ) {
        const char *e = ln_end(p);

        ++nrow;
        for (int c = 0; c < ncol; ++c) {
            const char *cs;
            size_t cl;

            if (!tbl_cell(p, e, c, &cs, &cl))
                continue;
            {
                char tmp[BODY_CELL_MAX];

                cell_copy(cs, cl, tmp, sizeof tmp);
                {
                    int cwpx = text_width(tmp);

                    if (cwpx > cw[c]) cw[c] = cwpx;
                }
            }
        }
        p = e;
        if (*p == '\n')
            ++p;
    }

    /* 分隔行不画、也不占高度 */
    {
        int vis = nrow;
        const char *e2 = ln_end(start);
        const char *q  = e2;

        if (*q == '\n') ++q;
        if (q < end && is_tbl_sep(q, ln_end(q)))
            --vis;                     /* 有分隔行 */
        lines = vis;
        if (lines < 1)
            lines = 1;
    }

    /* 列宽：左右各 3px 内边距，最小 26px；超宽按比例压 */
    {
        int sum = 0;

        for (int c = 0; c < ncol; ++c) {
            cw[c] += 6;
            if (cw[c] < 26)
                cw[c] = 26;
            sum += cw[c];
        }
        if ((float)sum > w) {
            float k = w / (float)sum;

            sum = 0;
            for (int c = 0; c < ncol; ++c) {
                cw[c] = (int)((float)cw[c] * k);
                if (cw[c] < 26)
                    cw[c] = 26;
                sum += cw[c];
            }
        }
        if ((float)sum > w) {          /* 极窄屏兜底：按屏宽均分 */
            for (int c = 0; c < ncol; ++c)
                cw[c] = (int)(w / (float)ncol);
            sum = (int)w;
        }

        if (draw) {
            float total_h = (float)(lines * lh);
            float cx;

            /* 底 + 外框 */
            r_rect(&(Rect){ x, y, (float)sum, total_h, 0 }, w_c(C_SLOT_BG));
            r_frame_rect(&(Rect){ x, y, (float)sum, total_h, 0 },
                         w_c(C_SLOT_LINE), 1);

            /* 表头底（第一行） */
            r_rect(&(Rect){ x, y, (float)sum, (float)lh, 0 }, w_c(C_SLOT_ACC_LT));

            /* 逐行画文字与横线 */
            {
                float ry    = y;
                int   row_i = 0;

                for (p = start; p < end; ) {
                    const char *e = ln_end(p);
                    /* 分隔行只存在于表头下面那一行；用行号判，
                     * 不要用"内容像不像 ---"去猜（表头本身也可能全是横线）。 */
                    const bool sep = (row_i > 0) && is_tbl_sep(p, e);

                    if (!sep) {
                        float ccx = x;

                        for (int c = 0; c < ncol; ++c) {
                            const char *cs;
                            size_t cl;

                            if (tbl_cell(p, e, c, &cs, &cl)) {
                                char tmp[BODY_CELL_MAX];
                                int  ty = (int)(ry + (float)((lh - 16) / 2));

                                cell_copy(cs, cl, tmp, sizeof tmp);
                                if (ty < (int)ry)
                                    ty = (int)ry;
                                r_text(&(Rect){ ccx + 3.0f, (float)ty,
                                                (float)(cw[c] - 6), 16, 0 },
                                       tmp,
                                       row_i == 0 ? w_c(C_SLOT_ACC_DK)
                                                  : w_c(C_SLOT_FG));
                            }
                            ccx += (float)cw[c];
                        }
                        ry += (float)lh;
                    }
                    ++row_i;
                    p = e;
                    if (*p == '\n')
                        ++p;
                }
            }

            /* 竖线（含左右边框两侧，与 r_frame_rect 重合也无妨） */
            cx = x;
            for (int c = 0; c <= ncol; ++c) {
                r_vline(cx, y, total_h, w_c(C_SLOT_LINE));
                if (c < ncol)
                    cx += (float)cw[c];
            }

            /* 横线：表头下 + 每行下 */
            for (int r = 1; r <= lines; ++r)
                r_hline(x, y + (float)(r * lh), (float)sum, w_c(C_SLOT_LINE));
        }
        y += (float)(lines * lh);
    }

    if (y_out)
        *y_out = y;
    return lines;
}

/* 折叠代码尾注行：…… 另有 N 行已折叠。计数与绘制同源。 */
static int body_fold_note(int hidden, float x, float y_in, float w,
                          bool draw, float *y_out)
{
    char  note[48];
    int   lh = text_line_h();
    int   n;
    float y = y_in;

    if (hidden <= 0) {
        if (y_out) *y_out = y;
        return 0;
    }
    snprintf(note, sizeof note, "…… 另有 %d 行已折叠", hidden);
    n = text_line_count(note, (int)(w - 10.0f));
    if (n < 1) n = 1;
    if (draw)
        w_wrap(x + 8.0f, y, w - 10.0f, note, w_c(C_SLOT_MUTED), lh);
    y += (float)(n * lh);
    if (y_out) *y_out = y;
    return n;
}

/* ★★ 2026-12-20 / 2026-12-27：MSG_CODE 的绘制 —— 带「文件名 + ▶ 运行」头行的代码框。
 *   新增：默认**折叠**，只显示头行 + 前 2 行预览 + 「另有 N 行已折叠」；
 *   下屏页眉「展开/收起」切 g_msgs[i].code_open 看全文（HTML 可达 8KB/200 行，
 *   全量铺开会把消息流整个吞掉，用户翻不到别的消息）。 */
static int body_code_card(int i, float x, float y_in, float w,
                          bool draw, float *y_out)
{
    const int   lh = text_line_h();
    const char *s  = g_msgs[i].text;
    const bool  runnable = g_msgs[i].fpath[0] != '\0';
    const bool  open = g_msgs[i].code_open;
    float y = y_in;
    int   lines = 0, hidden = 0, shown;

    if (draw)
        g_code_vis = i;             /* 下屏出现「展开/收起」按钮 */

    if (draw) {
        const char *rl = runnable ? run_btn_text() : NULL;
        int         tw = rl ? text_width(rl) : 0;
        float       bw = (float)tw + 12.0f;
        float       bx = x + w - bw - 2.0f;
        Rect        hb = { x, y, w, (float)lh, 0 };

        r_round_rect(&hb, w_c(C_SLOT_ACC_LT), 4.0f);
        r_round_frame(&hb, w_c(C_SLOT_ACCENT), 1.0f, 4.0f);
        r_text(&(Rect){ x + 6.0f, y + 1.0f,
                        w - (float)(rl ? tw + 26 : 12), (float)lh, 0 },
               g_msgs[i].label[0] ? g_msgs[i].label : "?",
               w_c(C_SLOT_ACC_DK));
        if (rl) {
            Rect br = { bx, y + 2.0f, bw, (float)(lh - 4), 0 };

            r_round_rect(&br, w_c(C_SLOT_ACCENT), 3.0f);
            r_text(&(Rect){ br.x + 6.0f,
                            y + 2.0f + ((float)(lh - 4) - 16.0f) / 2.0f,
                            (float)tw, 16.0f, 0 },
                   rl, w_c(C_SLOT_BG));

            if (y >= (float)W_TOP_CONTENT_Y &&
                y + (float)lh <= (float)W_TOP_CONTENT_B) {
                g_run_shown = true;
                snprintf(g_run_label, sizeof g_run_label, "%s",
                         g_msgs[i].label);
                snprintf(g_run_path, sizeof g_run_path, "%s",
                         g_msgs[i].fpath);
            }
        }
    }
    y += (float)lh;
    lines += 1;

    shown = body_code_ex(s, s + strlen(s), x, y, w, draw,
                         open ? 0 : 2, &y, &hidden);
    lines += shown;
    lines += body_fold_note(hidden, x, y, w, draw, &y);
    if (y_out)
        *y_out = y;
    return lines;
}

/* 动作步骤卡（MSG_ACTION）：圆角小卡 + 左侧主色条 +「动作 · 结果」。
 * 与普通 AI 正文/用户气泡一眼区分，像 Agent 软件里的工具调用记录。 */
static int body_action_card(int i, float x, float y_in, float w,
                            bool draw, float *y_out)
{
    static char tmp[CHAT_AITXT + 16];
    const int   lh = text_line_h();
    int         n;

    snprintf(tmp, sizeof tmp, "动作 · %s", g_msgs[i].text);
    n = text_line_count(tmp, (int)(w - 16.0f));
    if (n < 1) n = 1;
    if (draw) {
        Rect r = { x, y_in, w, (float)(n * lh), 0 };

        r_round_rect(&r, w_c(C_SLOT_ACC_LT), 5.0f);
        r_round_frame(&r, w_c(C_SLOT_LINE), 1.0f, 5.0f);
        r_round_rect(&(Rect){ x + 4.0f, y_in + 3.0f, 3.0f,
                             (float)(n * lh) - 6.0f, 0 },
                     w_c(C_SLOT_ACCENT), 1.5f);
        w_wrap(x + 11.0f, y_in, w - 16.0f, tmp, w_c(C_SLOT_ACC_DK), lh);
    }
    if (y_out) *y_out = y_in + (float)(n * lh);
    return n;
}

/* 正文（不含 badge）。返回行数。 */
static int body_layout(int i, float x, float y_in, float w,
                       bool draw, float *y_out)
{
    static char para[CHAT_AITXT + 64];   /* 拼连续普通行；static 避开深栈 */

    /* ★ 2026-12-20：file.write 写出的 HTML 走独立代码框消息（见 push_html_card） */
    if (g_msgs[i].kind == MSG_CODE)
        return body_code_card(i, x, y_in, w, draw, y_out);
    if (g_msgs[i].kind == MSG_ACTION)
        return body_action_card(i, x, y_in, w, draw, y_out);
    const char *s = g_msgs[i].text;
    const RColor fg = kind_color(g_msgs[i].kind);
    const int lh = text_line_h();
    float y = y_in;
    int   lines = 0;
    bool  badge_done = false;

    const char *p = s;

    while (*p) {
        const char *e = ln_end(p);

        /* ---- 1. 代码围栏 ---- */
        if (is_fence(p, e)) {
            const char *q     = (*e == '\n') ? e + 1 : e;
            const char *begin = q;
            const char *close = NULL;

            while (*q) {
                const char *qe = ln_end(q);

                if (is_fence(q, qe)) {
                    close = q;
                    break;
                }
                q = (*qe == '\n') ? qe + 1 : qe;
            }

            if (!badge_done) {
                if (draw)
                    w_wrap(x, y, w, kind_badge(g_msgs[i].kind),
                           kind_color(g_msgs[i].kind), lh);
                y += (float)lh;
                ++lines;
                badge_done = true;
            }

            /* close == NULL：流式还没吐完结束围栏，按"到末尾都是代码"画
             * 2026-12-27：默认折叠只显示前 3 个折行 + "另有 N 行已折叠"，
             * 展开态（code_open）才全画 —— 与 HTML 卡片共用同一枚页眉按钮。 */
            {
                const char *endp = close ? close : q;
                const bool  copen = g_msgs[i].code_open;
                int         hidden = 0;
                int         n;

                if (draw && endp > begin)
                    g_code_vis = i;
                n = body_code_ex(begin, endp, x, y, w, draw,
                                 copen ? 0 : 3, &y, &hidden);
                lines += n;
                lines += body_fold_note(hidden, x, y, w, draw, &y);
                p = close ? ln_end(close) : q;
                if (*p == '\n') ++p;
                continue;
            }
        }

        /* ---- 2. 表格：本行有竖线，且下一行是分隔行 ---- */
        if (has_pipe(p, e)) {
            const char *q = (*e == '\n') ? e + 1 : e;

            if (*q) {
                const char *qe = ln_end(q);

                /* 列数先数清楚：超过上限就不当表格（宁可原样显示，
                 * 也不要在 400px 上画一排只剩竖线的格子）。 */
                int nc = tbl_ncol(p, e);

                if (is_tbl_sep(q, qe) && nc >= 2 && nc <= BODY_TBL_MAXCOL) {
                    /* 找块尾：连续"有竖线"的行 */
                    const char *t = qe;
                    const char *blk_end;

                    if (*t == '\n') ++t;
                    blk_end = t;
                    while (*blk_end) {
                        const char *be = ln_end(blk_end);

                        if (!has_pipe(blk_end, be))
                            break;
                        blk_end = (*be == '\n') ? be + 1 : be;
                    }

                    /* ★ badge 必须在表格**之前**落位并占掉一行 ——
                     *   先画表格再补 badge 会把第一行盖掉（第一版就是这样）。 */
                    if (!badge_done) {
                        if (draw)
                            w_wrap(x, y, w, kind_badge(g_msgs[i].kind),
                                   kind_color(g_msgs[i].kind), lh);
                        y += (float)lh;
                        ++lines;
                        badge_done = true;
                    }

                    lines += body_table(p, blk_end, x, y, w, draw, &y);
                    p = blk_end;
                    continue;
                }
            }
        }

        /* ---- 3. 普通文本：累积连续的非特殊行 ---- */
        {
            size_t used = 0;

            para[0] = '\0';
            while (*p) {
                const char *pe = ln_end(p);
                const char *nx;
                bool special = is_fence(p, pe);

                if (!special && has_pipe(p, pe)) {
                    const char *nq = (*pe == '\n') ? pe + 1 : pe;

                    if (*nq && is_tbl_sep(nq, ln_end(nq)))
                        special = true;
                }
                if (special)
                    break;

                {
                    size_t n = (size_t)(pe - p);

                    if (used + n + 2 >= sizeof para)
                        n = sizeof para - used - 2;
                    if (n) {
                        memcpy(para + used, p, n);
                        used += n;
                    }
                    para[used++] = '\n';
                    para[used]   = '\0';
                }

                nx = (*pe == '\n') ? pe + 1 : pe;
                if (nx == p)                /* 防死循环（异常输入兜底） */
                    break;
                p = nx;
                if (!*p)
                    break;
            }

            /* 去掉末尾那个多余换行 */
            if (used > 0)
                para[used - 1] = '\0';

            if (!para[0]) {
                /* 特殊行解析失败（比如列数超限的表格）—— 至少把它画出来，
                 * 不能因为"画不好"就整行吞掉。 */
                size_t n = (size_t)(e - p);

                if (n >= sizeof para)
                    n = sizeof para - 1;
                memcpy(para, p, n);
                para[n] = '\0';
                p = (*e == '\n') ? e + 1 : e;
            }

            /* ★★ 2026-12-18：徽章**独占一行**，不再和首段拼成一条。
             *
             *   原来是 `"%s %s"`（徽章 + 空格 + 正文）拼给 w_wrap。两处毛病：
             *   1) 行数在两条路上各算一遍 —— census 用 text_line_count、
             *      绘制用 w_wrap 的返回值。差一行，后一条消息就会压到前一条
             *      上；真机上看到的"顶上两行字叠印"就是这个。
             *   2) 用户消息（"我"）和正文挤在同一行，一眼分不清谁在说话。
             *   独占一行之后：高度 = lh（徽章）+ 正文行数 × lh，量与画同源。 */
            if (!badge_done) {
                if (draw)
                    w_wrap(x, y, w, kind_badge(g_msgs[i].kind),
                           kind_color(g_msgs[i].kind), lh);
                y += (float)lh;
                lines += 1;
                badge_done = true;
            }
            if (draw)
                y = w_wrap(x, y, w, para, fg, lh);
            else
                y += (float)(text_line_count(para, (int)w) * lh);
            lines += text_line_count(para, (int)w);
            /* TEMP-CHECK：最后一条消息在内存里到底有多长（判断是文本被截，
             * 还是解析出错）。长度变化才打，不会刷屏。 */

        }
    }

    if (y_out)
        *y_out = y;
    return lines;
}

static int msg_layout(int i, float x, float y_in, float w, bool draw,
                      float *y_out)
{
    float y   = y_in;
    int   n   = 0;
    bool  open;

    /* 先数一遍，色带要用整块的高度。
     * ★ 正文交给 body_layout —— 它内部按段（代码/表格/普通）算，
     *   draw=false 与 draw=true 走的是同一套解析，行数不会漂。 */
    {
        float probe = y_in;
        int   sub   = body_layout(i, x, y_in, w, false, &probe);

        /* ★★ 2026-12-27：思考正文不再内联画进消息流（浮层负责显示，见
         *   think_win_render / think_view_render）。消息里只留一行折叠标题，
         *   所以思考写多长都不会改变这条消息的高度。 */
        if (think_header_shown(i)) {
            char hdr[72];

            open = think_is_open(i);
            snprintf(hdr, sizeof hdr, S(S0101),
                     (int)g_msgs[i].think_len,
                     open ? " ▼" : " ▶");
            sub += wrap_count(&probe, x, w, hdr, w_c(C_SLOT_MUTED), false);
        }
        n = sub;
    }

    if (!draw) {
        if (y_out)
            *y_out = y_in;
        return n;
    }

    /* ---- 绘制 ---- */
    r_rect(&(Rect){ x - 6, y - 2, 3, n * text_line_h(), 0 }, kind_bar(g_msgs[i].kind));

    y = body_layout(i, x, y, w, true, &y);

    if (think_header_shown(i)) {
        char hdr[72];

        open = think_is_open(i);
        snprintf(hdr, sizeof hdr, S(S0101),
                 (int)g_msgs[i].think_len,
                 open ? " ▼" : " ▶");
        y = w_wrap(x, y, w, hdr, w_c(C_SLOT_MUTED), text_line_h());
    }

    if (y_out)
        *y_out = y;
    return n;
}

static int msg_lines(int i)
{
    if (g_lines[i] > 0)
        return g_lines[i];

    int n = msg_layout(i, 0.0f, 0.0f, (float)W_TOP_USABLE, false, NULL);

    if (n < 1)
        n = 1;
    g_lines[i] = (short)n;
    return n;
}

/* 阅读区的可视高度（像素，不含顶部标题条与底部状态行）。 */
static float view_px(void)
{
    /* 2026-12-18：与 render_top 的 bottom 对齐（原来这里多减了一行
     * text_line_h()，滚到最底时最后一行会被裁掉半行 —— 用户看到的
     * 就是"有字被切掉"）。阅读区就是 [W_TOP_CONTENT_Y, W_TOP_CONTENT_B)。 */
    return (float)(W_TOP_CONTENT_B - W_TOP_CONTENT_Y);
}

/* 全部消息排成一列的总高度（像素）。 */
static float content_px(void)
{
    float h = 0.0f;

    for (int i = 0; i < g_count; ++i)
        h += (float)(msg_lines(i) * text_line_h());
    return h;
}

/* 合法区间的下限 = "内容末尾贴住阅读区底部"，也就是最新那一端。
 * 内容比一屏还短时没有可翻的，下限就是 0（等于上限）。 */
static float scroll_floor(void)
{
    float minp = view_px() - content_px();

    return minp > 0.0f ? 0.0f : minp;
}

/* 视口是不是停在最新那一端。
 * 容差 0.5px：g_top_px 是 float 累加出来的，恰好相等不该靠运气。 */
static bool at_newest(void)
{
    return g_top_px <= scroll_floor() + 0.5f;
}

/* 把 g_top_px 夹回合法区间：上限 0（内容顶端对齐），下限 = 末尾贴底。 */
static void scroll_clamp(void)
{
    float minp = scroll_floor();

    if (g_top_px < minp)
        g_top_px = minp;
    if (g_top_px > 0.0f)
        g_top_px = 0.0f;
}

/* 滚动只有这一个实现：主循环的摇杆/十字键、请求进行中的心跳都走它。
 * n > 0 = 往回看更早的（内容下移），n < 0 = 往更新的方向。
 * 顺手维护 g_follow：滚到最底就是"我要跟着最新"，
 * 离开最底就是"我在读上面，别动我"。 */
static void scroll_by_lines(int n)
{
    if (n == 0)
        return;
    g_top_px += (float)n * (float)text_line_h();
    scroll_clamp();
    g_follow = at_newest();
}

/* 回到"最新"：内容末尾贴着阅读区底部。
 * 内容比一屏短时自然就是 0；比一屏长时是那个负的下限。
 *
 * ★★ 2026-12-08 修：这里原来写的是 `g_top_px = 0.0f`，而 scroll_clamp()
 *   只在「小于下限」时往上夹 —— 0 不在下限之下，于是**永远不会被修正**。
 *   结果是：内容一超过一屏，视口就一直钉在最顶上，最新回复在屏幕外面，
 *   而 status 里看是 `top=0`（像是"刚打开"），极容易被当成"没滚动"。
 *   这就是用户说的"生成表格了看不到"的直接原因之一。
 *   真正的"最新"只有一个落点：scroll_floor()（末尾贴底；短内容时为 0）。 */
static void scroll_to_newest(void)
{
    g_top_px = scroll_floor();
    scroll_clamp();
}

/* ★ reanchor 现在是「排版一变就回到最新」。
 *
 * 原来它按"行预算"挑一个起始下标，再由 render 从那一条开始顶格画 ——
 * 那套和像素模型不兼容，而且每收到一段增量就要重挑下标，
 * 长回复时屏幕会一格一格地抖。改成像素模型后，"最新"只有一个落点：
 * 末尾贴底。要不要停在别处，由用户推摇杆决定。 */
static void reanchor(void)
{
    if (g_follow) {
        scroll_to_newest();
        return;
    }
    /* 用户正在往上读：内容虽然变长了，但**不许动他的视口**。
     * 只做一次钳制 —— 否则列表挤掉最旧一条时（CHAT_MAX）偏移会飞出区间。 */
    scroll_clamp();
}

/* 时间戳在这一个地方落地：所有"往列表里加一条"的路都经过它，
 * 于是不可能出现"某几类消息忘了带时间"的漏网。
 *
 * ★★ 2026-12-05：**返回写入的下标**（B-20）。
 *
 *   原来返回 void，调用方只能自己先 `slot = g_count` 再 push。这在列表
 *   没满时恰好相等，一旦满了 push 会先左移一格，于是"记下的下标"和
 *   "真正写进去的下标"差一格 —— 而调用方拿那个下标去判断
 *   `slot < g_count`，从第 47 条起**永远为假**：回复不落列表、流式增量
 *   全被丢掉、屏上停在「正在问…」。这种"同一个量算两遍"的写法不该存在，
 *   谁写进去谁回报，调用方不再需要算术。 */
static int push_msg_ts(MsgKind kind, const char *text, bool in_ctx,
                       unsigned ts)
{
    if (g_count >= CHAT_MAX) {
        /* 满了就挤掉最旧的：屏幕本来就放不下更早的内容。
         * ★ 2026-12-27：先放掉被挤掉那条的思考缓冲（动态分配的）；
         *   搬移后末槽会留一份**重复指针**，下面初始化时只清字段、不 free。 */
        msg_think_clear(0);
        memmove(g_msgs, g_msgs + 1, sizeof(Msg) * (CHAT_MAX - 1));
        g_count = CHAT_MAX - 1;

        /* ★★ 2026-12-05：行数缓存必须**跟着一起左移**（B-21）。
         *
         *   原来只搬了 g_msgs。g_lines[i] 记的是"左移前第 i 条"的行数，
         *   于是从第一条起整体错位一格：content_px() 的总高、scroll_floor()
         *   的下限、render_top() 的"跳过消息"判断全部跟着错 —— 表现是
         *   摇杆滚到一半顶住、或整条消息漏画，而且只在列表真满之后出现，
         *   平时看不出来。
         *
         *   最后一格不用清：下面 text_changed(g_count) 会把它置 0 重算。 */
        memmove(g_lines, g_lines + 1, sizeof(short) * (CHAT_MAX - 1));

        /* ★ 挤掉一条之后**所有下标都往左挪了一格**，打开的思考块也要跟着挪，
         * 否则它指向的是下一条 —— 用户点开的是 A 条的思考，屏幕上展开的
         * 却是 B 条。这种"差一格"的 bug 在截图上看着完全正常。 */
        if (g_think_open > 0)
            --g_think_open;
        else if (g_think_open == 0)
            g_think_open = -1;
    }
    snprintf(g_msgs[g_count].text, CHAT_AITXT, "%s", text);
    g_msgs[g_count].kind = kind;
    g_msgs[g_count].label[0] = '\0';
    g_msgs[g_count].fpath[0] = '\0';
    g_msgs[g_count].code_open = false;
    g_msgs[g_count].think     = NULL;
    g_msgs[g_count].think_cap = 0;
    g_msgs[g_count].think_len = 0;
    g_msgs[g_count].skip = !in_ctx;
    g_msgs[g_count].ts = ts;
    text_changed(g_count);
    ++g_count;

    /* 跟着滚到底部：新消息出现却要手动往下翻，是最招人烦的 */
    reanchor();

    return g_count - 1;         /* 真正写进去的那一格（见上面的长注释） */
}

static int push_msg(MsgKind kind, const char *text, bool in_ctx)
{
    return push_msg_ts(kind, text, in_ctx, (unsigned)time(NULL));
}

/* 文件名是不是 .html / .htm（大小写不敏感；结尾匹配，不认 "a.html.bak"）。 */
static bool name_is_html(const char *n)
{
    static const char *const EXT[2] = { ".html", ".htm" };

    if (!n)
        return false;
    for (int e = 0; e < 2; ++e) {
        size_t el = strlen(EXT[e]);
        size_t nl = strlen(n);
        size_t i;

        if (nl <= el)
            continue;
        for (i = 0; i < el; ++i) {
            char c = n[nl - el + i];

            if (c >= 'A' && c <= 'Z')
                c = (char)(c - 'A' + 'a');
            if (c != EXT[e][i])
                break;
        }
        if (i == el)
            return true;
    }
    return false;
}

/* ★★ 2026-12-20：AI 用 file.write 写出的 HTML → 对话里的一条**代码框**
 *   消息（MSG_CODE，带文件名头行和「▶ 运行」）。用户原话：「它那个 HTML
 *   文件没有写出一个代码框一样的感觉，和现在的 AI 智能体一样搞出一个
 *   代码框的感觉」。
 *
 *   为什么是独立一条消息而不是拼进 AI 回复正文：
 *     ① 拼进去会被 push_reply_chunks 的 1KB 切点从代码中间劈开 ——
 *        一个代码框变成两三条气泡，后半截还没了底色；
 *     ② 正文会进上下文（skip=false）。把 8KB HTML 挂进下一轮请求等于
 *        白烧几 KB token。代码框走 skip=true：只给人看 —— 模型自己知道
 *        它写了什么，结果由 [act] 那条系统说明回灌。
 *
 *   超过 CHAT_AITXT 时显式截断并写在代码框最后一行（绝不静默截断）。
 *   当前 CHAT_AITXT=8448、内容上限 8192 + 注释 200 以内，正常走不到截断。 */
static void push_html_card(const char *name, const char *content, unsigned ts)
{
    static char buf[CHAT_AITXT];
    static char note[192];
    size_t len = strlen(content);
    char   path[192];
    const char *base = strrchr(name, '/');
    int idx;

    if (actions_name_is_abs(name))
        snprintf(path, sizeof path, "%s", name);
    else
        snprintf(path, sizeof path, "%s/%s", actions_dir(), name);

    if (len + sizeof note + 2 >= sizeof buf) {
        size_t keep = sizeof buf - sizeof note - 2;

        while (keep > 0 && ((unsigned char)content[keep] & 0xC0) == 0x80)
            --keep;
        snprintf(note, sizeof note, S(S1036), (int)len, (int)keep);
        memcpy(buf, content, keep);
        buf[keep] = '\n';
        snprintf(buf + keep + 1, sizeof buf - keep - 1, "%s", note);
    } else {
        memcpy(buf, content, len + 1);
    }

    idx = push_msg_ts(MSG_CODE, buf, false, ts);
    snprintf(g_msgs[idx].label, sizeof g_msgs[idx].label, "%s",
             base ? base + 1 : name);
    snprintf(g_msgs[idx].fpath, sizeof g_msgs[idx].fpath, "%s", path);
    text_changed(idx);
    reanchor();
    app_note("chat: html card %s (%d B)%s", g_msgs[idx].label, (int)len,
             len + sizeof note + 2 >= CHAT_AITXT ? " truncated" : "");
}

/* --------------------------------------------------------------------------
 * 语音输入
 *
 * 麦 → 文字这一段分两层：voice.c 只管波形，asr.c 只管"波形变字"。
 * 这里只做**编排**：什么时候开始、什么时候收尾、结果往哪儿放。
 *
 * ⚠️ 操作逻辑：**按住 ZL 说话、松手即停**（PTT），5 秒硬上限只作兜底。
 * 停录的权威触发只有 ZL 释放边沿 —— 不再用「静音检测自动收尾」
 * （voice_silent_long）：3DS 底噪下，说话中途一停顿就会被误切、要重录，
 * 那才是体感"反应慢/不准"的真正来源。去掉后松手立刻开始识别，反应最快。
 * 上行只发「有声音那段 + 两端留白」（见 voice.c），不浪费带宽也不咬字。
 * ----------------------------------------------------------------------- */

/* ASR 的配置来源：卡上的 asr.txt。只有 provider 名和 Key，
 * 地址仍在编译期表里（见 asr.h）。
 * 每次进屏重读 —— 用户随时可能在电脑上改这个文件，和 phrases 一个道理。 */
#define ASR_CFG_PATH "sdmc:/3ds/aiconsole/asr.txt"

/* 音量条（纯 ASCII —— ▁▃ 这类"块元素"字符 3DS 内置字体里没有字形，
 * 画出来是一堆豆腐块）。
 *
 * 做这个是为了让"有没有真的采到声音"**当场看得见**：
 * 模拟器里的麦克风是静音的（RMS≈0），不把它露出来的话，
 * 用户按完 ZL 只看到一句"识别失败"，分不清是自己没说话、
 * 还是这台机器根本采不到声 —— 上个版本就是这样，
 * 我把"麦克风能用"和"真能听到声音"当成一件事，白查了半天。
 * 门限对得上是采集层的 VOICE_RMS_GATE 的 1/4/2/4 档。 */
static const char *voice_bar(int rms)
{
    static char b[10];
    /* 6 格 7 档。门限按"量级"分而不是等分 —— 说话时 RMS 通常在
     * 几百到几千，静音底噪是个位数，直接线性等分会把 0~300 全挤在第 1 格。 */
    int n = (rms < 50) ? 0 : (rms < 200) ? 1 : (rms < 400) ? 2
          : (rms < 800) ? 3 : (rms < 1600) ? 4 : (rms < 3200) ? 5 : 6;
    int i;

    b[0] = '[';
    for (i = 0; i < 6; ++i)
        b[1 + i] = (i < n) ? '=' : ' ';
    b[7] = ']';
    b[8] = '\0';
    return b;
}

/* ---- 语音黑匣子：单独的 voice.log --------------------------------------
 *
 * 为什么另开一个文件，而不是复用 boot_mark：
 *   boot.log 是**滚动**的（64KB 上限），而主循环每 32 帧就刷一行 iter/frame ——
 *   两分钟就能把 64KB 填满。于是"上一趟按过 ZL 没有、卡在哪一步"这类证据
 *   会被帧日志挤掉。2026-11-18 就是这么丢的：卡上 boot.log 里一条 asr 都没有，
 *   只能得出"这趟没触发识别"，而真正要回答的是"为什么没触发"。
 *
 * 语音已经被反复报"不能用"，所以它必须有**不会被挤掉**的记录：
 *   ZL 边沿、麦克风初始化结果、录音时长/RMS、ASR 的 provider/字节/HTTP/耗时/错误。
 * 追加写 + 立即 fclose，走 FTP 就能直接看。
 */
static void vlog(const char *fmt, ...)
{
    char    buf[192];
    va_list ap;
    FILE   *f;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    f = fopen("sdmc:/3ds/aiconsole/voice.log", "ab");
    if (!f)
        return;
    fprintf(f, "%llu %s\n", (unsigned long long)osGetTime(), buf);
    fclose(f);
}

/* 录音期间的状态行节流：每 250ms 更新一次（每帧写会闪，也会白耗 SD 之外的
 * 东西）。g_voice_shown 记的是"上次写过的 250ms 刻度"。 */
static int g_voice_shown = -1;

static void voice_live_status(void)
{
    int step = voice_ms() / 250;

    if (step == g_voice_shown)
        return;
    g_voice_shown = step;
    app_status_set("录音 %.1fs %s", voice_ms() / 1000.0, voice_bar(voice_rms()));
}

static void voice_begin(void)
{
    if (!voice_available()) {
        /* 说清"是什么没有"，不要一句"语音不可用"打发 ——
         * 模拟器里这就是常态，用户得知道是"这台机器/这个环境"而不是坏了。 */
        app_status_set(S(S0103));
        app_note("voice: unavailable mic_rc=%d", voice_mic_rc());
        vlog("begin FAIL unavailable mic_rc=%d", voice_mic_rc());
        return;
    }
    /* ★ 已经在录就不重开（2026-12-04）。
     *   两个入口都会调到这里：按住 ZL、点下屏麦克风钮。以前没有这道闸，
     *   于是"先点了麦克风钮、再顺手按住 ZL"会把已经录了几秒的缓冲
     *   **清零重来** —— 用户看到的是"说了一半突然没了"，日志里是
     *   两行 begin ok 中间夹一段没有 stop 的录音。
     *   不重开不等于不理它：下面按住期间照样 pump，松手照样收尾。 */
    if (g_rec) {
        vlog("begin SKIP already recording ms=%d", voice_ms());
        return;
    }
    if (!voice_start()) {
        app_status_set(S(S0104));
        app_note("voice: start failed rc=%d", voice_mic_rc());
        vlog("begin FAIL start rc=%d", voice_mic_rc());
        return;
    }

    g_rec         = true;
    g_asr_armed   = false;
    g_voice_shown = -1;
    app_status_set(S(S0105));
    app_note("voice: begin");
    vlog("begin ok");
}

static void voice_finish(void)
{
    int n;
    int ms;
    int rms;
    size_t sent;

    if (!g_rec)
        return;                 /* 幂等：松手那一帧可能同时被 VAD 触发 */

    n    = voice_stop();
    ms   = voice_ms();
    rms  = voice_rms();
    /* 实际送上去的字节数（voice_pcm 只给"有声音"那段，静音不发）。
     * captured= 是录了多少，sent= 是发多少 —— 两个数分开写，真机上
     * 才能一眼看出裁剪有没有生效（sent 明显小于 captured 才对）。 */
    sent = 0;
    voice_pcm(&sent);
    g_rec = false;

    if (ms < VOICE_MIN_MS) {
        app_status_set(S(S0106));
        app_note("voice: too short ms=%d bytes=%d rms=%d", ms, n, rms);
        vlog("stop TOO_SHORT ms=%d bytes=%d rms=%d", ms, n, rms);
        return;
    }

    app_note("voice: captured ms=%d bytes=%d rms=%d sent=%d",
             ms, n, rms, (int)sent);
    vlog("stop ok ms=%d bytes=%d rms=%d sent=%d", ms, n, rms, (int)sent);
    /* 不连续诊断：正常应当没有这一行。有就说明这一次录音的**开头被丢掉过**，
     * 识别不准的原因在采集侧，跟识别服务无关（见 voice.c 的 g_resync）。 */
    if (voice_resync_count() > 0)
        vlog("stop WARN resync=%d skipped=%d", voice_resync_count(),
             voice_skipped_bytes());
    app_status_set(S(S0107));
    g_asr_armed = true;         /* 下一帧才真的发（见文件头两帧拆法的说明） */
}

/* 识别结果落地（原 do_asr 的后半段）。
 *
 * 拆出来的原因：真正的网络请求已经挪到工作线程（见下方 asr_poll），
 * 主线程只在"线程真的跑完了"这一刻做界面更新 —— 原来那一版是在主循环里
 * 直接同步发请求，Baidu 换 token + 上传最多能卡 30 秒，屏上什么都动不了，
 * 用户看到的就是"卡死"（2026-11-18 用户报的就是这个）。
 *
 * 参数用值拷贝 `r`：下面的界面代码全是按 `r.` 写的，
 * 改成指针得把几十处 `.` 换 `->`，那种大范围机械替换最容易漏一处。 */
/* 识别起点（毫秒）。声明放在这里是因为 asr_apply 要拿它算耗时，
 * 而真正的状态块在 asr_apply 之后（见下方"异步识别"那一段）。 */
static u64 g_asr_t0;

/* 前向声明：asr_apply 要把语音结果放到"看得见的文本框"里，会调它们
 * （定义在后面的键盘格一节）。 */
static void chat_ime_enter(void);
static void chat_tab_after(int prev);

static void asr_apply(const AsrResult *src, size_t n)
{
    AsrResult r = *src;

    boot_mark("asr", "done ok=%d http=%ld", (int)r.ok, r.http);
    /* 结论行：耗时 + HTTP + 错误原文。
     * voice.log 里 begin/done **成对**出现才说明请求真的发出去了：
     *   只有 begin 没有 done → 卡在请求里（线程没回来）
     *   http<0              → 根本没连上（DNS/TLS/超时）
     *   http=401/403        → 连上了被拒（Key/额度）
     * 这三种在屏上都只显示一句"识别失败"，所以必须在这里能分开。 */
    vlog("asr done ok=%d http=%ld ms=%d len=%d err=%s",
         (int)r.ok, r.http, (int)(osGetTime() - g_asr_t0), r.text_len,
         r.err[0] ? r.err : "-");
    /* 网络三段耗时（DNS/TCP/TLS）—— 用来复核"连接复用"到底有没有生效。
     * 第一次是冷的，第二次起 dns/conn/tls 应当明显变小。 */
    {
        double td = 0.0, tc = 0.0, tl = 0.0, tt = 0.0;
        asr_last_timing(&td, &tc, &tl, &tt);
        app_note("voice: net dns=%.2f conn=%.2f tls=%.2f total=%.2f retried=%d",
                 td, tc, tl, tt, asr_retried());
    }

    if (r.ok && r.text[0]) {
        /* **追加**到输入框尾部，而不是覆盖：语音接着键盘打是很自然的需求
         * （先输了"帮我看"，再接着说"这个文件"）。
         *
         * ★ 但追加有个必须留痕的分支（2026-12-04）：输入框里如果**本来就
         *   有字**（上一句识别结果没发出去、或手打的没发），追加出来的
         *   就是"旧 + 新"混在一行。用户看到"怎么又带上以前的内容了"，
         *   而这条日志能把两种完全不同的原因分开：
         *     have=0 → 是识别服务返回了旧内容（采集/上传的问题）
         *     have>0 → 是输入框里原本就有东西（界面没清干净）
         */
        size_t have = strlen(g_input);
        size_t add  = strlen(r.text);

        vlog("asr apply append have=%d add=%d", (int)have, (int)add);
        if (have + add + 2 < CHAT_TEXT) {
            snprintf(g_input + have, CHAT_TEXT - have, " %s", r.text);
        } else {
            snprintf(g_input, CHAT_TEXT, "%s", r.text);
            r.truncated = true;
        }

        /* ★★ 2026-12-27 用户报的 bug：「语音系统返回的内容应该在文本框上面啊，
         *   但是里头却不会返回。」
         *
         *   根因是**显示位置与写入位置错位**，不是识别没结果：
         *   ① 上面把识别文字追加到 `g_input` 末尾，但文本光标 `g_cur` 还停在
         *      老位置（空输入时是 0）。内容框只显示光标附近两行 —— 新追加的
         *      整段落在视野外，字在缓冲里、屏幕上没有。
         *   ② 一进对话页默认停在「选项」格（g_tab==0），这一格**根本不画
         *      输入框**（画的是选项列表）。在这里按住 ZL 说完话，结果没有
         *      任何可见的地方，只剩状态行一行小字。
         *
         *   现在两处一起修：
         *     · 光标移到文本末尾，让刚说的字落在内容框可见范围；
         *     · 若当前不在键盘格（或输入法没展开），自动切到键盘格并展开，
         *       让"文本框"出现在屏幕上、结果就摆在里面。 */
        if (app_current() == SCREEN_CHAT) {
            int prev = g_tab;

            if (g_tab != 1) {
                g_tab = 1;
                chat_tab_after(prev);       /* g_tab==1 时内部调 chat_ime_enter */
            }
            if (!dockui_ime_active())
                chat_ime_enter();
            dockui_ime_cursor_end();
        }

        app_voice_report(1);
        app_status_set(S(S0109), r.text_len,
                       r.truncated ? S(S0110) : "");
        app_note("voice: ok len=%d %s", r.text_len, r.text);
    } else {
        /* 状态行只有 384px —— 与 do_send 失败分支同一条规矩：
         * 理由全文走对话流（w_wrap 会折行），这儿只留一句短提示。
         * 早先写成 "识别失败：%s（原因看 status.txt）"，把 curl 的
         * 原文（"没连上：Timeout was reach"）塞进去直接撑爆版面，
         * 护栏报的是"467px > 384px"，看的人只会以为是文案超长，
         * 不会想到是"为什么要把整句话塞进状态行"。 */
        app_voice_report(2);
        /* 短提示必须**能区分原因**。早先一律报"识别失败，原因看下面那条"，
         * 于是"provider 选了个连不通的域名"（curl -28，屏上显示没连上）
         * 和"Key 填错了/没额度了"（HTTP 401）在屏上长得一模一样 ——
         * 用户照着"没连上"去查网线、查代理，永远查不到真正的错。
         * 仍守 384px 的规矩：状态行只给一句短话（约 15 个半角），
         * 具体理由走对话流。
         *
         * http < 0  = curl 层面没连上（域名不可达 / DNS / TLS）
         * http 401/403 = 连上了但被拒（Key 不对、没额度、provider 名下没这模型）
         * http 其它 = 服务器回了业务错误码 */
        if (r.ok)
            app_status_set(S(S0111));
        else if (r.http < 0)
            app_status_set(S(S0112));
        else if (r.http == 401 || r.http == 403)
            app_status_set(S(S0113), r.http);
        else
            app_status_set(S(S0114));

        /* ★★ 必须把原因**写进对话流**，否则上面那句"原因见上屏"是空头支票。
         *
         * 2026-10-10 真机反馈原话：「我都没看到上屏有文字」——
         * 这一支早先只调了 app_status_set()（下屏状态行）和 app_note()，
         * 而 **app_note 写的是 status.txt，要拔卡拷出来才看得到**，
         * 对话流一个字都没写。于是上屏干干净净，
         * 用户只知道"连接失败"，连"是没配 Key 还是超时"都分不出来。
         *
         * 这与 do_send 的失败分支是同一条规矩（那里早就这么做了）：
         * 状态行只有 384px，**理由全文一律走对话流**（w_wrap 会折行）。 */
        {
            char why[512];
            if (r.ok)
                snprintf(why, sizeof why, S(S0760),
                         (unsigned)n);
            else
                snprintf(why, sizeof why, S(S0116),
                         r.err[0] ? r.err : S(S0117));
            push_msg(MSG_SYS, why, false);
        }
        app_note("voice: fail http=%ld body=%d model_len=%d clamped=%d %s",
                 r.http, asr_last_body_len(), asr_last_model_len(),
                 asr_last_clamped(), r.err);

        /* ★ 2026-12-04：失败当场落盘一份独立证据。
         *
         *   为什么不能只靠 app_note：它是写进 status.txt 的备注区，而
         *   status.txt **只在正常退出时整体落盘**。真机"语音失败 + 卡死 +
         *   长按电源强退"之后，status.txt 是 0 字节 —— 现场一点证据都不剩，
         *   上一轮就是这样，只能靠猜。
         *
         *   所以这里单独写 asr_last.txt：一失败就落，不看退出流程，
         *   也不去动 status.txt 的字段（frames 那些还是退出时那份为准）。 */
        {
            FILE *af = fopen("sdmc:/3ds/aiconsole/asr_last.txt", "wb");
            if (af) {
                fprintf(af, "http=%ld body_len=%d model_len=%d clamped=%d\nerr=%s\n",
                        r.http, asr_last_body_len(), asr_last_model_len(),
                        asr_last_clamped(), r.err);
                fclose(af);
            }
        }
    }
}

/* ---- 异步识别：请求放工作线程，主循环继续画 ----------------------------
 *
 * 为什么必须异步：换 token（12s 超时）+ 上传（15s 超时）都在 asr_transcribe
 * 里同步跑，跑在主线程上就是**整屏冻结**。Baidu 那条链路在国内本来不慢，
 * 但 3DS 的 TLS 握手 + 100KB 上行叠起来是秒级，用户体感就是"死了"。
 *
 * 并发边界：识别期间 chat_ready() 返回 false —— 同一时刻只有一条网络请求
 * 在用 httpx 的连接池。这条不是洁癖，是池子有共享状态（见 shared/httpx.c），
 * 两条请求同时抓池子里的连接本来就是未定义行为。
 */
static Thread        g_asr_th;
static volatile int  g_asr_done;      /* 线程自己置 1，唯一完成判据 */
static const void   *g_asr_pcm;
static size_t        g_asr_n;
static AsrResult     g_asr_res;
/* 60 秒那条"还在等"只报一次，别每帧都刷屏（vlog 是真写 SD 卡）。 */
static bool          g_asr_warned;

/* ★★ 2026-12-04：删掉了原来的 `g_asr_busy`，改由**线程指针**做唯一判据。
 *
 *   原来有两个变量描述同一件事：`g_asr_busy`（界面认为在跑）和
 *   `g_asr_th`（线程真的活着）。它们会分家，而分家就是本文件里
 *   最难受的一类 bug：
 *     · asr_poll 超时那一支把 g_asr_th 置空、却没管还在跑的线程，
 *       接着 do_asr 又建了第二个线程 —— 两个线程同时用 httpx 的
 *       连接池（那个池是单线程假设的），回来的结果互相覆盖。
 *     · chat_leave 里 join 完把 busy 清掉、却没有 asr_apply，
 *       用户刚说的话就这么静默丢了（真机 voice.log 里表现为
 *       「asr begin 之后没有 asr done」，而屏上什么都不显示）。
 *   一个状态一个变量，就不会有"它俩谁说的是真的"这个问题。 */
static bool asr_pending(void) { return g_asr_th != NULL; }

/* 请求进行中的心跳（定义在 chat_handle 之前，见那里的长注释）。
 * 在这里只用地址，所以前置声明就够，不必把整段搬到前面。 */
static bool chat_live_tick(void *user);

static void asr_thread_main(void *arg)
{
    (void)arg;
    asr_transcribe(g_asr_pcm, g_asr_n, &g_asr_res);
    g_asr_done = 1;
}

static void do_asr(void)
{
    const AsrDef *d = asr_current();

    if (asr_pending())
        return;                       /* 上一轮还没回来，别叠第二条请求 */

    g_asr_pcm = voice_pcm(&g_asr_n);
    if (g_asr_n < 2) {
        app_status_set(S(S0108));
        app_note("voice: empty pcm");
        vlog("asr SKIP empty pcm");
        return;
    }

    boot_mark("asr", "begin provider=%s model=%s bytes=%d",
              d->name, d->model, (int)g_asr_n);
    app_note("voice: asr provider=%s model=%s bytes=%d key=%d refilled=%d",
             d->name, d->model, (int)g_asr_n, asr_key()[0] ? 1 : 0,
             asr_key_refilled());
    /* 这一行是排"到底卡在哪"的起点：有它、没有 done，就是在请求里；
     * 连它都没有，说明根本没走到识别（ZL 没读到 / 录得太短）。 */
    vlog("asr begin provider=%s model=%s bytes=%d key=%d",
         d->name, d->model, (int)g_asr_n, asr_key()[0] ? 1 : 0);

    memset(&g_asr_res, 0, sizeof g_asr_res);
    g_asr_done = 0;
    g_asr_t0   = osGetTime();
    g_asr_warned = false;

    /* ★ 2026-12-04：栈从 32KB 加到 96KB。
     *   TLS 握手 + 160KB 上行这段（mbedTLS 的 record 缓冲在栈上）深浅
     *   跟传输量有关，32KB 在建连时够、在大包时不一定 —— 而 3DS 上
     *   栈溢出**不报错**，只是悄悄踩坏别的东西然后线程不动了。
     *   256MB 的机器上多给 64KB 栈是划算的保险。 */
    g_asr_th = threadCreate(asr_thread_main, NULL,
                            96 * 1024, 0x30, -2, false);
    if (!g_asr_th) {
        /* 线程建不出来（内存不够）→ 退回同步。宁可卡一次，也别静默不识别。 */
        app_note("voice: threadCreate failed, sync fallback");
        asr_transcribe(g_asr_pcm, g_asr_n, &g_asr_res);
        asr_apply(&g_asr_res, g_asr_n);
        return;
    }

    app_status_set(S(S0107));         /* 正在识别… */
}

/* 每帧调一次：完成了就收线程 + 落地结果，没完成就什么都不做
 * （状态行在 do_asr 里已经设成"正在识别…"，一直在那儿就说明在跑）。
 *
 * ── 超时策略（2026-12-04 重写）────────────────────────────────
 * 旧版：60 秒没回来就把 g_asr_th 置空、当它不存在。
 *   两个后果都真的发生过：
 *     ① 线程并没有死，它还攥着 httpx 的连接池和 g_asr_pcm 指向的录音缓冲；
 *        下一条请求起来之后，两条线程同时用那个池 —— 结果互相串。
 *     ② chat_leave 那一支 join 完之后**没有 asr_apply**，
 *        用户说完的话就这么没了，屏上连"失败"都不显示。
 * 现在：分两级。
 *   60 秒 —— 只报警（"还在等"），线程保留。它会回来的，等它。
 *   180 秒 —— 才真的放弃。这时明确记一笔 "thread leaked"，
 *             因为那确实漏了一个线程，日志里必须能看见，
 *             而不是像以前那样装没事。
 */
static void asr_poll(void)
{
    unsigned el;

    if (!g_asr_th)
        return;

    if (g_asr_done) {
        /* 走到这里 done 已经是 1，join 立刻返回；
         * 用 U64_MAX 只是因为 libctru 没有"只探一下"的接口。 */
        threadJoin(g_asr_th, U64_MAX);
        threadFree(g_asr_th);
        g_asr_th   = NULL;
        asr_apply(&g_asr_res, g_asr_n);
        return;
    }

    el = (unsigned)(osGetTime() - g_asr_t0);

    if (!g_asr_warned && el > 60000u) {
        g_asr_warned = true;
        /* 屏上要能区分"还在上传"和"已经死了" —— 这两个在旧版里
         * 全是同一句"正在识别…"，用户只能干等。 */
        app_status_set(S(S0107));
        app_note("voice: asr slow %u ms, still waiting", el);
        vlog("asr SLOW %u ms (kept)", el);
    }

    if (el > 180000u) {
        g_asr_th = NULL;              /* 无超时 join 接口，只能放弃 */
        app_status_set(S(S1012));
        app_note("voice: asr ABANDONED %u ms (thread leaked)", el);
        vlog("asr ABANDONED %u ms thread leaked", el);
    }
}

/* ---- 「复制代码」：3DS 没有系统剪贴板，落点只能是输入框 ----------------
 *
 * 为什么不自动发送：复制的目的是"拿去改一行再发"，自动发就把改的机会堵死了。
 *
 * 只认**最后一个助手消息**里的第一个代码块。理由：面板那一行是一句话命令，
 * 用户按下去时心里想的是"刚才那段"，让他再选一次反而更绕。
 */
static const Msg *last_code_msg(void)
{
    for (int i = g_count - 1; i >= 0; --i) {
        /* 不按 kind 过滤：用户消息里也可能贴代码，而"复制最近一段代码"
         * 对两者都成立。按 kind 过滤过一次，结果助手消息的 kind 判定
         * 与这里不一致，整行一直是灰的 —— 判据越少越不容易错。 */
        if (strstr(g_msgs[i].text, "```"))
            return &g_msgs[i];
    }
    return NULL;
}

static bool copy_has(void)
{
    return g_count > 0 && last_code_msg() != NULL;
}

static void copy_run(void)
{
    const Msg *m = last_code_msg();
    size_t         n;
    char           tmp[CHAT_TEXT];

    if (!m) {
        app_status_set(S(S0988));
        return;
    }
    n = codebox_first_block(m->text, tmp, sizeof tmp);
    if (n == 0) {
        app_status_set(S(S0988));
        return;
    }
    snprintf(g_input, CHAT_TEXT, "%s", tmp);
    app_status_set(n >= sizeof tmp - 1 ? S(S0990) : S(S0989), (int)n);
    app_note("chat: copy code %d bytes to input", (int)n);
}

/* ---- 「选项」面板第 6 行：回到底部（2026-12-18）----
 *
 * 用户要的：「添加一个按钮，可以直接滚到最底下」。
 * 3DS 只有下屏能摸，所以按钮放在下屏的选项面板里（dock 的宿主回调）。
 *
 * 滚到最新 = scroll_to_newest()，并且把 g_follow 重新置 true ——
 * scroll_to_newest 自己只管 g_top_px，g_follow 还是"正在读上面"的旧值；
 * 不置回来的话，下一次流式增量 reanchor 不会跟到底，视口会停在半路。 */
static bool jump_at_bottom(void)
{
    return at_newest();
}

static void jump_to_bottom(void)
{
    bool was = at_newest();

    scroll_to_newest();
    g_follow = true;
    app_status_set(S(was ? S1031 : S1029));   /* 已在最新 / 回到底部 */
    app_note("chat: jump to bottom (was_bottom=%d)", (int)was);
}

static void do_send(void)
{
    /* 黑匣子：发送键是"卡死/没反应"投诉的高发路径，每次按都留痕 */
    boot_mark("do_send", "in_len=%d have_key=%d offline=%d",
              (int)strlen(g_input), (int)g_have_key, (int)chat_offline());

    if (g_input[0] == '\0') {
        app_status_set(S(S0118));
        return;
    }
    /* 识别中：明确说"在识别"，不要落到下面那句"没配 Key"上 ——
     * 用户刚说完话就按发送是最自然的动作，给错提示会被当成"语音功能坏了"。 */
    if (asr_pending()) {
        app_status_set(S(S0107));
        return;
    }
    if (!chat_ready()) {
        app_status_set(S(S0119));
        return;
    }

    /* 用户自己开口 = 一轮新任务，自动续跑的预算从这里重新算。 */
    g_auto_seq = 0;
    /* 同理，发送 = 我要看最新。用户可能刚才翻在上面读旧内容，
     * 这时候新消息落到屏幕外、他以为没发出去。 */
    g_follow = true;

    if (g_translate) {
        const char *pfx = uistr_lang() ? S(S0895) : S(S0894);
        size_t n = strlen(pfx);
        if (n + strlen(g_input) + 1 < CHAT_TEXT) {
            memcpy(g_pending_text, pfx, n);
            snprintf(g_pending_text + n, CHAT_TEXT - n, "%s", g_input);
        } else {
            /* 拼不下就退回普通发送并说清楚 —— 静默截断会让模型只拿到
             * 半句原文，译出来的东西完全跑偏，而用户看不出为什么。 */
            snprintf(g_pending_text, CHAT_TEXT, "%s", g_input);
            app_status_set("%s", S(S0896));
        }
    } else {
        snprintf(g_pending_text, CHAT_TEXT, "%s", g_input);
    }
    push_msg(MSG_ME, g_input, true);

    /* ★ 用户自己说的话**立刻**落盘，不等 AI 回复。
     * 早先只有"成功回复后"才整份保存，于是：网络断、Key 失效、用户中途退出
     * —— 他刚打的那段话一个字都不会留在卡上。而"我说过的话"恰恰是他最
     * 不愿意丢的东西。 */
    if (!chatlog_append(true, g_input, g_msgs[g_count - 1].ts))
        app_note("chat: append(me) FAILED len=%d", (int)strlen(g_input));

    /* 占位消息：先占个位，请求回来后原地替换成真内容。
     * 它**不进上下文**（in_ctx=false）—— 万一请求失败、这条留在了
     * 列表里，下一轮把它当"AI 说过的话"发出去就荒谬了。
     *
     * ★ 下标由 push 回报（B-20）：以前是 `slot = g_count` 再 push，
     *   列表满时差一格 → 从第 47 条起回复全部丢失。 */
    g_pending_slot = push_msg(MSG_AI, S(S0120), false);

    g_input[0] = '\0';
    g_pending = true;

    /* 状态行说清楚"这次到底在干什么"。离线演示时还写"正在请求"就是在撒谎 ——
     * 用户会以为网通了。 */
    if (chat_offline())
        app_status_set(S(S0121));
    else
        app_status_set(app_cfg()->ai.stream ? S(S0122) : S(S0123));
}

/* 这次对话实际在用的服务商：仓库激活条目优先（chat_enter 已把它的
 * provider 存进 g_provider），其次 key.txt，最后默认。
 * 显示和请求必须用同一个来源 —— 屏上写着 zhipu、请求却发去 deepseek
 * 是最坑人的不一致。 */
static const ProviderDef *chat_provider(void)
{
    /* ★ 每次解析之前，把配置里的自定义网址/模型喂给 provider 层。
     *
     * 放在这里而不是"配置一改就同步"，是因为这里**就是**"这次请求用哪家"
     * 的唯一定夺处 —— 只要请求从这儿出去，喂进去的一定是最新的。
     * 散着同步（改配置处一次、进屏处一次）迟早会漏一处，
     * 而漏掉的那处是**静默**的：自定义地址为空 → 请求发不出去。 */
    provider_set_custom(app_cfg()->ai.base_url, app_cfg()->ai.model);

    if (g_provider[0])
        return provider_find(g_provider);
    return provider_find(app_cfg()->ai.provider);
}

/* 当前服务商是不是"离线演示"。
 * ★ 判据是 **p->offline**（见 provider.h），既不是判名字、也不是判"网址为空"。
 *   判名字：以后加第二个离线源要改两处。
 *   判空网址：**自定义服务商没填网址时也是空串**，会被静默当成演示 ——
 *   2026-10-16 就是这条逼出了 offline 字段。 */
static bool chat_offline(void)
{
    return chat_provider()->offline;
}

/* 现在能不能把消息发出去。
 * 有 Key 当然能；没有 Key 但服务商是离线演示也能 —— 不需要 Key 正是它的卖点。
 * 界面上一切"能不能发"的判断都该走这里，别再散着判 g_have_key。 */
static bool chat_ready(void)
{
    /* 识别还没回来时不许发对话：同一时刻只允许一条网络请求走 httpx，
     * 见 asr_poll 上方那段"并发边界"。 */
    if (asr_pending())
        return false;
    /* ⚠️ 豆包**必须先判**：它走登录态、不走 API Key，
     * 所以"有没有 Key"这个判据对它恒为假。不单独分这一支的后果是
     * 「已经扫码登录好豆包」的用户在对话屏被拦住，而提示让他去配一个
     * **豆包根本没有的 Key** —— 方向完全错了，他会去找一个不存在的东西。 */
    if (chat_provider()->fmt == PROVIDER_FMT_DOUBAO)
        return db_load_cookie() && db_has_cookie();
    return g_have_key || chat_offline();
}

/* ---- 长回复切块 ----
 * 一条回复再长也不能裁尾巴：超出上限时按显示预算切成几条连发。
 *
 * ★★ 2026-12-08：512 → 1023（= CHAT_AITXT - 1）。
 *
 *   512 是**按条滚动时代**的预算（"8 行 × 29 个全角字"）—— 那时一屏只画
 *   8 行，一条消息超过就必须断开，否则下面几条永远看不见。
 *   2026-12-04 滚轮改成**像素模型**之后这个前提已经不成立：一条消息多长
 *   都能连续滚过去，再按 512 切只会把一句话从中间劈成两条 AI 气泡。
 *
 *   用户实测踩到的就是这个：593 字节的回复被切成 512 + 81，
 *   前一条正好停在"接上"，后一条从"服务商之后…"开始 ——
 *   屏幕上像话说了一半就没了（而且后一条 skip=true，不进上下文）。
 *
 *   现在上限与显示上限对齐：正常回复一条就是一整条。真正的超长回复
 *   （>1023 字节）仍然分条，那时代码本来就要处理，机制留着。 */
#define REPLY_CHUNK 1023

/* 把切点对齐到 UTF-8 码点起点 —— 不许把多字节字符腰斩 */
static size_t utf8_floor(const char *s, size_t n)
{
    size_t i = n;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80)
        --i;
    return i;
}

static void push_reply_chunks(const char *reply, int first_slot)
{
    static char chunk[REPLY_CHUNK + 1];
    size_t len = strlen(reply);
    size_t off = 0;
    bool first = true;

    do {
        size_t n = len - off;
        if (n > REPLY_CHUNK)
            n = utf8_floor(reply + off, REPLY_CHUNK);
        memcpy(chunk, reply + off, n);
        chunk[n] = '\0';

        if (first && first_slot >= 0 && first_slot < g_count) {
            /* 第一块进占位槽 —— 消息已经占着位置，原地替换。
             * 顺手把它转成"有效对话"：占位时它是 skip 的，现在里面
             * 是真的 AI 回复了，必须让后续轮次能把它当上下文。 */
            snprintf(g_msgs[first_slot].text, CHAT_AITXT, "%s", chunk);
            g_msgs[first_slot].skip = false;
            text_changed(first_slot);
        } else {
            push_msg(MSG_AI, chunk, true);
        }
        first = false;
        off += n;
    } while (off < len);
}

/* --------------------------------------------------------------------------
 * 流式：回调 + 帧内刷新
 * ----------------------------------------------------------------------- */

/* --------------------------------------------------------------------------
 * 流式期间把验收脚本推进一格
 *
 * 主循环是 handle() → render()，而整个流式都跑在 handle() 里面 ——
 * 也就是说这几秒钟 main.c 的帧循环**一步都没走**，autorun 的 wait/shot
 * 跟着一起停摆。后果是 M 趟那句"回复过程中连拍"全部落在流式结束之后：
 * 四张截图一模一样（2026-10-01 实测，ink 全是 0.797，等于什么都没证明）。
 *
 * live_flush 是流式期间唯一周期性执行的地方，就让它顺手推一下脚本。
 * 附带效果是脚本在流式期间的节奏按 live_flush 的 60ms 走，比主循环的
 * ~300ms 快 —— 这正是我们要的：连拍才会落在吐字过程中。
 * ----------------------------------------------------------------------- */
static void pump_autorun(void)
{
    static u64 last;
    u32 keys = 0;
    int tx = -1, ty = -1;
    int stick_y = 0;
    const char *shot = NULL;
    bool quit = false;
    u64 now;

    if (!autorun_active())
        return;

    /* 自己压一个 200ms 的闸门：脚本的 wait 是按帧算的，而主循环在模拟器里
     * 约 0.2s 一帧。若跟着 live_flush 的 60ms 推，流式期间脚本会跑快 3 倍，
     * 最后那张"回复完成"的截图会在吐字还没结束时就按下去。 */
    now = svcGetSystemTick();
    if (last && now - last < (u64)CPU_TICKS_PER_MSEC * 200)
        return;
    last = now;

    autorun_tick(&keys, &tx, &ty, &stick_y, &shot, &quit);

    /* ★ 流式期间唯一的"用户还能操作"的地方就是这里（和 live_flush 的
     *   真机按键轮询）。脚本要能验"按下停止会怎样"，就必须认这条路 ——
     *   脚本的键是合成的，不会出现在 hidKeysDown() 里。 */
    if (!g_live_cancel && (keys & KEY_B)) {
        g_live_cancel = true;
        app_note("live: cancel requested by script at %d bytes", (int)g_live_len);
    }

    /* keys 丢掉：流式期间不响应按键（"取消"是 M7 的事）。
     * quit 也丢掉：脚本喊退出也不能在这儿退，会把连接留在半路。
     * stick_y 同样丢掉：脚本的摇杆是合成量，不经过 hid，没法表达"推到多深"；
     * 真机上的摇杆**已经能用了** —— 走的是 chat_live_tick（请求心跳里读键），
     * 那条路和这里是分开的两条，互不干扰。 */

    if (shot) {
        char name[48];
        shot_mkdirs(SHOT_DIR);
        snprintf(name, sizeof name, "%s", shot);
        shot_sanitize(name);
        shot_save_both(SHOT_DIR, name);
    }
}

/* --------------------------------------------------------------------------
 * 流式进度取证：按**内容进度**自动截图
 *
 * 为什么不靠脚本连拍：脚本的 wait 是按帧算的，而流式整个阻塞在 handle()
 * 里，主循环停摆、帧号不走 —— 四张会全拍在流式结束之后（2026-10-01 实测）。
 * pump_autorun 让它能在流式期间继续走，但那是**时间驱动**的，快慢取决于
 * 渲染耗时，于是同一份代码有时拍到过程、有时全拍到结尾（两次实测交替出现）。
 *
 * 改按内容驱动：长度每涨一档就存一张。长度是单调的，因而必然拍到
 * 递增的几个阶段 —— 这件事不依赖任何时序假设，也就没有竞态可言。
 * ----------------------------------------------------------------------- */
static void live_snap(void)
{
    char name[32];

    /* g_live_slot >= 0 表示"正有一条消息在被边收边改"，即流式进行中 */
    if (g_live_slot < 0 || g_live_snap >= LIVE_SNAP_N)
        return;
    if (g_live_len < (size_t)(g_live_snap + 1) * LIVE_SNAP_STEP)
        return;

    /* 用 if 而不是 while：一次增量跨过好几档时只存一张（那张对应的是
     * 已经长到的地方）。while 会在同一个内容状态下连拍几张一模一样的。 */
    ++g_live_snap;
    /* 名字里带**轮次**：多轮对话时每轮都会产生 stream_1..4，
     * 不带轮次前缀的话后一轮会把前一轮的图覆盖掉。 */
    snprintf(name, sizeof name, "stream_%d_%d", g_send_seq, g_live_snap);
    shot_mkdirs(SHOT_DIR);
    shot_save_both(SHOT_DIR, name);
}

/* 把当前屏重画一遍然后提交。只在流式回调里调。
 *
 * ★★ 必须**两屏都画完再提交一次** —— 与主循环 app_render() 完全同一条规矩。
 *
 * r_end() 里的 gfxSwapBuffers() 是**全局**的：它翻转所有屏幕的缓冲索引，
 * 而不是"当前 target"那一块。早先这里"只画上屏就 r_end()"，
 * 于是底屏的索引照样翻、却没有新内容写进去 ——
 * 底屏在**最近两次画过的内容**之间来回翻。
 * 那两块内容只要有一点不同，用户看到的就是"底屏一直在闪"。
 * 2026-10-10 真机反馈的正是这个（离线演示生成回复时最明显：
 * 流式刷新约 60ms 一次，翻得慢，眼睛看得清）。
 *
 * 早先这里的注释写着"底屏内容与输入状态无关，少画一块屏 = 每次刷新省一半时间"——
 * 省时间的**前提是不动它的缓冲**，而 r_end() 做不到。
 * 省下来的那点时间，不值一块闪屏的底屏。
 * （顺带修好：live_snap() 拍的是两屏，底屏不再会拍到一个中间态。） */
static void live_flush(void)
{
    const Screen *s = screen_get(app_current());

    if (!s || !s->render_top)
        return;

    /* 流式期间唯一还活着的周期点，就在这里收「停止」。
     * 只认按下沿，且停一次就够 —— g_live_cancel 置上之后不再重复记。 */
    if (!g_live_cancel) {
        hidScanInput();
        if (hidKeysDown() & KEY_B) {
            g_live_cancel = true;
            app_note("live: cancel requested at %d bytes", (int)g_live_len);
        }
    }

    r_target(R_SCREEN_TOP);
    r_begin(w_c(C_SLOT_BG));
    w_overflow_reset();          /* 每帧从零计，与 app_render 一致 */
    s->render_top();

    /* 底屏一并重画。**不要**在这里再 w_overflow_reset()：
     * 主循环也是"上屏之前重置一次、两屏共用这个计数"，
     * 多重置一次会把上屏刚记下的溢出数抹掉。 */
    if (s->render_bottom) {
        r_target(R_SCREEN_BOTTOM);
        r_begin(w_c(C_SLOT_BG));
        s->render_bottom();
    }

    r_end();                     /* 两屏都画完了才换 —— 这是修复的关键 */

    /* 帧已提交，此刻 canvas 就是用户正看着的样子 —— 在这里取证，
     * 拍到的就是"吐字吐到一半"的画面。 */
    live_snap();
    pump_autorun();

    g_live_tick  = svcGetSystemTick();
    g_live_count = 0;
}

/* 回调：每收到一段增量就被 chatapi 叫一次。
 * 这里只做三件事 —— 追加、节流、必要时刷屏；不做任何耗时操作。
 *
 * 增量**直接追加到槽位自己的缓冲**里，不额外做一份累积副本：
 * 多一份副本就要每次拷贝整个前缀（O(n²)），而槽位的 text[] 本来就是
 * 我们要显示的东西，长度上限也是它自己的上限。 */
static bool on_delta(const char *delta, bool reasoning, void *user)
{
    (void)user;

    /* 用户按了 [B]：从这里往下不再追加。false 会让 chatapi 把 stop 置上，
     * sink 返回 0，curl 断开 —— 已经追加进去的字一个都不会丢。 */
    if (g_live_cancel)
        return false;

    if (g_live_slot < 0 || g_live_slot >= g_count)
        return true;

    size_t n = strlen(delta);

    /* ★ 思考与正文**分开累积**。
     *
     * 混在一起的话用户看到的是"AI 一边回答一边自言自语"，而且
     * 思考动辄几百上千字，会把正文的 1KB 上限直接吃光 —— 那才是真事故：
     * 答案是空的，界面上却有一大段字。 */
    if (reasoning) {
        /* ★★ 2026-12-27：**思考不再有固定上限**。
         *   msg_think_append 按需 realloc（初始 4KB，翻倍扩容），长任务思考写到
         *   内存用尽为止；只有内存真的不够时才失败：保留已有内容 + 记一笔 OOM，
         *   不崩、也不把流掐断。 */
        if (msg_think_append(g_live_slot, delta, n)) {
            /* ★★ 2026-12-27 第二轮：不再 text_changed / reanchor —— 思考正文走
             *   顶屏浮层（小窗 / 阅读页），不进消息排版，思考再长也不会把内容
             *   顶走或触发滚动。浮层正开着（且跟着尾巴）时让它跟到最新。 */
            if (g_think_open == g_live_slot)
                think_view_follow();
        } else if (!g_think_oom_note) {
            g_think_oom_note = true;
            app_note("think: OOM at %d bytes", (int)g_msgs[g_live_slot].think_len);
            app_status_set("内存不足，思考内容停止记录（正文不受影响）");
        }
        /* 流式收思考期间那块自动展开（think_is_open 会认这个标志）——
         * 真机上思考可能持续好几秒，这段时间屏幕不能是一片空白。 */
        g_live_thinking = true;
    } else {
        char *dst = g_msgs[g_live_slot].text;

        /* 正文开始 = 思考阶段结束。**先落标志再 text_changed** —— 折叠标题
         * （"思考过程（N 字）"）从这一刻起回到消息流里，行数缓存要按
         * "有标题"的那份重算（流式思考期间标题不画，见 think_header_shown）。 */
        g_live_thinking = false;

        /* ★★ 2026-12-27：这里原来卡在 REPLY_CHUNK+1(1024) —— 流式正文超 1023 字节后
         *   **后面的增量全被丢掉**，屏上正文停在 1023 字节像个死机（真机实测）。
         *   放宽到整个槽位 CHAT_AITXT(8448)。结束时 push_reply_chunks 照旧按
         *   REPLY_CHUNK 切块落盘。 */
        if (g_live_len + n < (size_t)CHAT_AITXT) {
            /* ★ 2026-12-18：第一段正文到达时先清掉占位文案（「正在思考…」/
             * 它的计时版，见 do_real_send 与 live_wait_beat）再写 ——
             * 否则增量会拼在占位后面。空增量（n == 0）不清：
             * 那会把占位抹成一个空泡泡，反而不如留着。 */
            if (g_live_len == 0 && n > 0)
                dst[0] = '\0';
            memcpy(dst + g_live_len, delta, n);
            g_live_len += n;
            dst[g_live_len] = '\0';
            text_changed(g_live_slot);

            /* 滚到底：新内容出现却要手动翻，是最招人烦的 */
            reanchor();
        }

        /* 长度轨迹只记**正文**：把思考的长度混进来的话，
         * "文本在增长"这条证据会变得含糊（思考一停数字就不动了）。 */
        while (g_live_trace < LIVE_TRACE_N &&
               g_live_len >= (size_t)(g_live_trace + 1) * LIVE_TRACE_STEP) {
            app_note("live: len=%d", (int)g_live_len);
            ++g_live_trace;
        }
    }

    /* 长度轨迹：给"文本在增长"留一条**不依赖截图时机**的证据。
     * 截图那条路受帧率和阻塞影响（见 pump_autorun 的注释），日志不受 ——
     * 它由回调自己写，长度就在手边。跨过每一档记一条，于是 status.txt
     * 里留下一串严格递增的 len：比对图更难糊弄，也不用人眼看。
     * while 而不是 if：一次增量可能跨过好几档（长 token 或补记）。 */
    while (g_live_trace < LIVE_TRACE_N &&
           g_live_len >= (size_t)(g_live_trace + 1) * LIVE_TRACE_STEP) {
        app_note("live: len=%d", (int)g_live_len);
        ++g_live_trace;
    }

    ++g_live_count;

    /* 节流判据：满 CHAT_LIVE_TOKENS 个 token，或者距上次刷屏够 CHAT_LIVE_MS。
     * tick 换算是整数乘除 —— CPU_TICKS_PER_MSEC 是 double，参与运算会把
     * 除法/转换拉进软浮点，这里先算成整数常量。 */
    bool by_time = (svcGetSystemTick() - g_live_tick)
                   >= (u64)CPU_TICKS_PER_MSEC * CHAT_LIVE_MS;
    bool by_tok  = g_live_count >= CHAT_LIVE_TOKENS;

    if (by_time || by_tok)
        live_flush();

    return true;      /* 继续要；用户叫停的场景留给 M7 的取消键 */
}

/* 回复长度档位 → max_tokens。抽出来给**两处**用：do_real_send（真发）与
 * 上下文环（预估）。
 * ★ 必须是同一个函数，不能两边各写一个映射表：max_tokens 是请求体前缀的
 *   一部分（chatapi 的 build_prefix 会把它写进 JSON），两边不一致的话
 *   "预估 3000 字节、实际 3200"这种对不上没人背得动 —— 而环的意义
 *   就在于"发送前就知道会带多少"。
 * 300 大约是一屏对话的量；1200 够写完整攻略步骤。数值保守是因为 3DS 的
 * 屏就那么大，再长也只是滚屏成本，没有信息增量。 */
static int reply_max_tokens(void)
{
    int base;

    switch (app_cfg()->ai.reply_len) {
    case CONFIG_REPLY_SHORT: base = 300;  break;
    case CONFIG_REPLY_LONG:  base = 1200; break;
    default:                 base = 600;  break;
    }

    /* ★★ 2026-12-04：开了思考就必须**另外**给推理留预算。
     *
     *   实测（deepseek-chat，thinking.enabled + reasoning_effort=high）：
     *   `max_tokens=64` 时 finish_reason=length、reasoning_content 161 字符、
     *   **content 一个字都没有** —— 推理 token 是从同一个 max_tokens 里扣的。
     *   也就是说"开了思考反而没答案"，而界面上只会显示一条空的回复，
     *   用户完全看不出是自己打开的那个旋钮造成的。
     *
     *   加的量按档位递增：推理长度本来就随档位涨（low 常见 200~400 token，
     *   high 能到 1000+）。多出来的这部分不占请求体（max_tokens 就是个整数），
     *   只是允许模型想得更久。
     *
     * ★ 2026-12-18：700/1000/1300 → 1000/2200/5000。原因有二：
     *   ① "高"这一档现在真的是 max（见 chatapi.c thinking_json 的说明），
     *      推理量比原来那个被服务端等同于 medium 的 "high" 大得多；
     *   ② 用户要 AI 写 HTML/代码（file.write 8KB 上限）—— 正文也在
     *      同一个 max_tokens 里，给思考留不够就会把答案挤成半截。
     *   EXTRA 表与 chatapi.c 的档位一一对应（1=低 2=中 3=高）。 */
    if (app_cfg()->ai.thinking > 0) {
        static const int EXTRA[4] = { 0, 1000, 2200, 5000 };
        int lvl = app_cfg()->ai.thinking;
        if (lvl > 3) lvl = 3;
        base += EXTRA[lvl];
    }
    return base;
}

/* 从下标 end（**不含**）往前数 CHAT_CTX_TURNS 条有效对话，填进 turns，
 * 返回条数。text 借用 g_msgs 的指针，不复制 —— 调用期间 g_msgs 不动，
 * 而复制一份要多养 8×1024 字节的静态区，不值。
 *
 * ★ do_real_send 与上下文环**共用这一个函数**（铁律：预估与实测同源）。
 *    各写一遍的后果是"环说带 5 条、实际发 2 条"，而用户无从判断谁在撒谎。
 *    抽的时候特意连"从 end-1 往回数"这个边界一起搬，没让它变成
 *    "传个数进来、怎么挑我自己算"—— 那种抽法迟早在一侧悄悄改窄。 */
static int collect_turns(int end, ChatTurn *turns)
{
    int n_turns = 0;
    int start;
    int seen = 0;

    if (end > g_count)
        end = g_count;          /* 防御：调用方算错下标时不许读到界外 */
    start = end - 1;

    while (start >= 0 && seen < CHAT_CTX_TURNS) {
        if (!g_msgs[start].skip && g_msgs[start].text[0])
            ++seen;
        --start;
    }
    ++start;

    for (int i = start; i < end; ++i) {
        if (g_msgs[i].skip || !g_msgs[i].text[0])
            continue;
        turns[n_turns].mine = msg_mine(i);
        turns[n_turns].text = g_msgs[i].text;
        ++n_turns;
    }
    return n_turns;
}

/* 拼 system 消息 = 人设 + 记忆 + 回答语言 + 运行手册 + 上一轮动作结果。
 *
 * 为什么必须拼：AI 只有知道"这台机子上我能触发哪几个动作、动作怎么写"，
 * 才可能说出能被本地执行的东西；而手册是 KB 量级的内容，config 里那个
 * CONFIG_MAX_PROMPT 的字段塞不下，也不该混进去 —— 手册要能单独换、
 * 要能审计，它是内容不是人设。
 *
 * ★ 抽出来给两处用：do_real_send（真发）与上下文环（预估）。
 *   环要报"这次会带多少字节"，而其中最大的一块正是这份手册 ——
 *   不让两边走同一个函数，环就只能猜，而猜出来的数字不如不显示。
 *
 * ⚠️ consume = false 时**不消费**动作结果（只读 peek）。
 *    环每帧都在算，真消费的话上一轮的动作结果会被它擦掉，
 *    等真发送时模型反而收不到 —— 这种 bug 在屏上完全看不出来。
 *
 * ⚠️ adbuf（手册暂存）是函数内的静态 Scratch，两个调用方共用一份：
 *    请求路径在 open_and_send 里就把 body 序列化完了，之后不再读它，
 *    所以流式渲染期间环重算不会碰到在飞的请求。 */
static size_t build_sysprompt(char *sp, size_t cap, const char **adoc,
                              bool consume)
{
    static char adbuf[AGENTDOC_MAX];
    size_t spn = 0;
    size_t adl = 0;
    const char *asrc = NULL;   /* 手册是从内嵌副本来的，还是卡上那份 */

    if (!sp || cap == 0)
        return 0;
    sp[0] = '\0';
    if (adoc)
        *adoc = "";

    if (app_cfg()->ai.system_prompt[0]) {
        spn = strlen(app_cfg()->ai.system_prompt);
        if (spn > cap - 3)
            spn = cap - 3;
        memcpy(sp, app_cfg()->ai.system_prompt, spn);
        sp[spn++] = '\n';
        sp[spn++] = '\n';
        sp[spn]   = '\0';
    }

    /* ---- AI 记忆：关于用户的长期事实 ----
     * 放在人设之后、手册之前：人设讲"你是谁"，记忆讲"你面对的是谁"，
     * 手册讲"你能做什么"。这个顺序模型最容易分层对待。
     * 标记用英文 —— 它是给模型的指令，不是给用户看的界面文案。 */
    if (app_cfg()->ai.memory[0]) {
        int n = snprintf(sp + spn, cap - spn,
                         "[About the user]\n%s\n\n", app_cfg()->ai.memory);
        if (n > 0 && spn + (size_t)n < cap)
            spn += (size_t)n;
    }

    /* ---- 回答语言 ----
     * 明确发一条指令，而不是"让模型自己跟着上下文走"：
     * 界面英文但历史里有中文时，模型会摇摆，同一个会话里中英混着来。
     * 0 = 跟随界面（换算成具体语言），1 = 中文，2 = 英文。 */
    {
        int rl   = app_cfg()->ai.reply_lang;
        int lang = (rl == 0) ? uistr_lang() : (rl - 1);
        int n = snprintf(sp + spn, cap - spn, "%s\n\n",
                         lang ? "Reply in English." : "Reply in Chinese.");
        if (n > 0 && spn + (size_t)n < cap)
            spn += (size_t)n;
    }

    /* ---- 当前安全等级（2026-12-18）----
     *
     * 为什么不写：模型不知道用户把等级调到了哪一档 —— 手册里那张 L0-L5
     * 表是**静态规则**，它没法从中读出"现在适用哪一条"。真机上用户的
     * 原话：已经把等级开到 L5，它仍回「沙箱是设备代码里写死的，我没有
     * 越过它的入口」，然后只肯写 out/ 里的 TXT。
     * 这一行就是告诉它"现在这一档能做什么"，与手册的规则表配成一对。
     *
     * 选语言跟手册一致（uistr_lang）：手册是中文的，规则表也是中文，
     * 这条注解用同一种语言读起来才对得上。 */
    {
        int         lvl  = app_cfg()->security.current_level;
        const char *hint = (lvl >= 5) ? S(S1032)
                         : (lvl == 4) ? S(S1033) : S(S1034);
        int n = snprintf(sp + spn, cap - spn, hint, lvl);

        if (n > 0 && spn + (size_t)n < cap)
            spn += (size_t)n;
    }

    /* 手册不在就**没有手册**，不做兜底文本。
     * 宁可这一轮少份约束，也不能拿程序自己编的、或过期的假手册骗模型 ——
     * 那等于给模型一张错地图，比没有地图更糟。 */
    if (agentdoc_load(adbuf, sizeof adbuf, &adl, &asrc)) {
        if (adoc)
            *adoc = asrc ? asrc : "?";
        if (adl > cap - spn - 1)
            adl = cap - spn - 1;    /* 装不下就到此为止，绝不写出界 */
        memcpy(sp + spn, adbuf, adl);
        spn += adl;
        sp[spn] = '\0';
    }

    /* ---- 上一轮动作的结果，回灌给模型 ----
     * 放进 system 而不是塞进对话历史：塞进历史会被当成"用户说过的话"，
     * 下一轮它可能复述给用户听。它是**系统告诉它的事实**。
     * 消费一次即清：同一份结果重复发会让模型以为出了两次不同的结果。 */
    if (consume) {
        const char *res = app_act_result_get();
        if (res) {
            size_t rl = strlen(res);
            if (spn + rl + 40 < cap)
                spn += (size_t)snprintf(sp + spn, cap - spn,
                                        S(S0124), res);
            app_act_result_clear();
        }
    }
    return spn;
}

static void do_real_send(void)
{
    /* 静态区：2.2KB 的结构体放栈上会把发送路径的栈深顶起来
     * （单线程、一次只有一个请求，静态化是安全的） */
    static ChatResult res;
    bool ok;
    bool stream_ok = false;         /* 流式路径是否真的成功了（探针用） */
    const ProviderDef *p = chat_provider();
    const bool want_stream = app_cfg()->ai.stream;

    /* 第几轮。多轮对话里每轮都会产生 stream_N_*.bmp，得能区分开。 */
    ++g_send_seq;

    /* ★★ 2026-12-06：取消标志**必须在这里清**，不能留在流式分支里。
     *   心跳（chat_live_tick）开头第一件事就是 `if (g_live_cancel) return false`，
     *   而心跳现在两条路都挂（见 chatapi.c 的 open_and_send）。标志若残留，
     *   上一轮按过 B，这一轮**请求刚发出去就被自己掐断** —— 报的还是
     *   "用户取消"，从界面上完全看不出是残留造成的。 */
    g_live_cancel = false;

    /* 黑匣子：HTTP 是阻塞的 —— 如果模拟器里请求挂死，
     * boot.log 停在 http begin、永远没有 done，就是铁证 */
    boot_mark("http", "begin provider=%s model=%s len=%d stream=%d",
              p->name, g_model[0] ? g_model : "-",
              (int)strlen(g_pending_text), (int)want_stream);

    /* ---- 上下文：把之前几轮带上，让模型知道我们在聊什么 ----
     *
     * 本次这句**不**放进来 —— 它单独作为 user_text 发。放两遍模型会
     * 以为你说了两次，轻则答两遍，重则开始复读。
     *
     * 只取最近 CHAT_CTX_TURNS 条**有效**对话（见 Msg.skip）。更早的对
     * 当下这轮几乎没用，却会先把请求预算（4KB）吃掉，结果是"该带的
     * 没带上、不该带的占着地方"。
     *
     * 挑选逻辑在 collect_turns() 里，和上下文环共用 —— 见那里的注释。 */
    static ChatTurn turns[CHAT_CTX_TURNS];
    const int end = g_pending_slot - 1;   /* = 本次用户消息的下标，不含它 */
    int n_turns = collect_turns(end, turns);

    /* 打包成一次请求要带的全部背景。拼装本身在 build_sysprompt() 里，
     * 与上下文环共用（见那里的注释：环要报字节数，就不能另猜一套）。
     *
     * 缓冲放静态区：两段加起来 20 KB 上下，叠在这个函数的栈上不合适，
     * 这条路径（send）的栈深已经很有名了。 */
    static char g_sysprompt[CONFIG_MAX_PROMPT + CONFIG_MAX_MEMORY
                            + AGENTDOC_MAX + ACT_RESULT_MAX + 160];
    const char *adoc = "";     /* 探针用：这一轮到底带没带手册、哪来的 */
    size_t spn = build_sysprompt(g_sysprompt, sizeof g_sysprompt,
                                 &adoc, true);

    /* 上下文轮数：按配置裁掉最早的。
     * 裁剪放在这里而不是保存历史时 —— 用户可能只想"这次少带点"，
     * 而不是把旧记录删掉（那是另一件事，chatlog 有自己的上限）。 */
    int keep = app_cfg()->ai.context_turns;
    int from = (n_turns > keep) ? (n_turns - keep) : 0;

    /* 回复长度 → max_tokens。映射表在 reply_max_tokens()，与环共用。 */
    int mt = reply_max_tokens();

    ChatCtx cx;
    cx.system_prompt = g_sysprompt;
    cx.turns         = turns + from;
    cx.n_turns       = n_turns - from;
    cx.max_tokens    = mt;
    cx.conversation_id = g_conv_id;      /* 续聊；空 = 服务端新建 */

    /* 探针：多轮和人设到底有没有生效，必须能从 status.txt 看出来 ——
     * 只看界面是看不出的（模型记不记得住上句，从一次回答判断不了）。
     *
     * 报的是**实际发出去的那份**的长度，不是 config 里那份：
     * 配置说带了手册而实际没读到，正是要抓的情况。
     * 顺带报手册来源：只报字节数的话，内嵌的那份和卡上过期的那份都是"N 字节"，
     * 从 status.txt 上分不出来。 */
    app_note("ctx: history=%d/%d sys=%d mt=%d doc=%s", n_turns - from, keep, (int)spn, mt, adoc);

    if (want_stream) {
        /* 流式：增量直接长进占位槽。
         *
         * ★★ 2026-12-18：**不再**在发请求前把占位文案清空。
         *
         *   原来这里 `text[0] = '\0'`，理由是"留着的话第一段增量会拼在它后面"。
         *   代价是首字节到之前屏上只剩一个**空的 AI 气泡** —— 而 do_real_send
         *   是阻塞的，这期间没有任何东西会重画它。用户看到的就是"回到对话页，
         *   一个空泡泡卡了好几秒"。现在占位文案一直留着（还被心跳写成
         *   「正在思考… Ns」，见 live_wait_beat），第一段正文到达时由 on_delta
         *   自己把它清掉。 */
        g_live_slot  = g_pending_slot;
        g_live_len   = 0;
        g_live_count = 0;
        g_live_trace = 0;
        g_live_snap  = 0;
        g_live_thinking  = false;
        g_think_oom_note = false;
        /* g_live_cancel 已在函数开头清过（见那里的注释：两条路共用） */
        g_live_tick  = svcGetSystemTick();
        if (g_live_slot >= 0 && g_live_slot < g_count) {
            /* 占位转正：内容马上要长进来，它从现在起是 AI 真的说过的话 */
            g_msgs[g_live_slot].skip    = false;
        }

        ok = chat_completion_stream(p->name,
                                    g_model[0] ? g_model : NULL,
                                    app_cfg()->ai.thinking,
                                    g_key, &cx, g_pending_text,
                                    on_delta, NULL, &res);
        g_live_slot = -1;
        /* 流结束（正常/失败/叫停都走这）：思考阶段标志归零；若刚才一直在想
         * （还没收过正文），折叠标题现在才该出现 → 让这条消息重排。 */
        if (g_live_thinking) {
            g_live_thinking = false;
            if (g_pending_slot >= 0 && g_pending_slot < g_count)
                text_changed(g_pending_slot);
        }
        stream_ok = ok;

        /* 叫停过的这一轮：ok 仍是 true（收多少算多少），但界面上得说清
         * "这不是完整回复"。★ 2026-12-05：这里**不再写状态行**（B-23）——
         * 原来写了「取消」，可两屏之后就被成功文案覆盖，用户一帧都看不见。
         * 状态行的权威落点是本函数末尾（`res.stopped` 分支），那里写着
         * 人话和保留的字数。这里只留一条日志。 */
        if (g_live_cancel) {
            app_note("live: stopped by user, kept=%d bytes", (int)g_live_len);
        }

        /* ★★ 2026-12-18：等首字节时按 B 叫停 —— 传输被中止（curl 回负值
         *   CURLE_ABORTED_BY_CALLBACK），和"流里按 B"是同一件事，不是失败。
         *   不在这里收口的话它会掉进下面的"退回非流式"，反手再发一条完整
         *   请求（还要等满 60 秒）—— 正好和"别继续了"相反。
         *   按叫停收尾：后面的路和流里叫停完全同一条。 */
        if (!ok && g_live_cancel && res.http_code < 0) {
            app_note("stream: aborted by user while waiting (kept=%d bytes)",
                     (int)g_live_len);
            ok        = true;
            stream_ok = true;       /* 与"流里叫停"同口径（见上） */
            res.stopped = true;
            res.error[0] = '\0';
        }

        if (!ok) {
            /* 退回非流式。理由要记下来 —— "为什么这条没流式"是个会被问的问题。
             * 前缀用 "chat: stream" 而不是 "chat:"，免得和"最终结果"那条
             * 混在一起：验收脚本会按前缀抓记录，两条同前缀会互相污染。 */
            app_note("stream: failed http=%d %s",
                     res.http_code, res.error[0] ? res.error : "?");
            /* 占位槽在我们手里被清空了，恢复成占位文案，免得空一条看起来像 bug */
            if (g_pending_slot >= 0 && g_pending_slot < g_count) {
                snprintf(g_msgs[g_pending_slot].text, CHAT_AITXT, "%s", S(S0120));
                text_changed(g_pending_slot);
            }

            /* ★★ 2026-12-18：**服务端已经回了 4xx 的失败不再退回非流式。**
             *
             *   400/401/403/404 是请求本身的问题 —— 退回非流式的 body 一个
             *   字节都没变，重发必然同样失败。代价是真金白银的时间：
             *   真机实测 400 时流式 1.6 秒失败、退回后又等 2.97 秒，合计
             *   4.6 秒主循环被挡在 do_real_send 里纹丝不动 —— 用户的原话是
             *   "确认之后回到主页面，那个地方卡顿了好久"。
             *   只有传输层没走通（curl 返回负值）或对面 5xx 才值得换条路再试。 */
            if (!(res.http_code >= 400 && res.http_code < 500)) {
                boot_mark("http", "stream fallback http=%d err=%s",
                          res.http_code, res.error);
                ok = chat_completion(p->name,
                                     g_model[0] ? g_model : NULL,
                                     app_cfg()->ai.thinking,
                                     g_key, &cx, g_pending_text, &res);
            } else {
                app_note("stream: http=%d 是客户端错误，不再退回非流式重发",
                         res.http_code);
            }
        }
    } else {
        ok = chat_completion(p->name,
                             g_model[0] ? g_model : NULL,
                             app_cfg()->ai.thinking,
                             g_key, &cx, g_pending_text, &res);
    }

    boot_mark("http", "done ok=%d http=%d", (int)ok, res.http_code);

    /* 报告"实际走了哪条路"。探针值进 status.txt，验收脚本据此断言 ——
     * 只看配置字段是不够的（配置说开、实际退回，正是要抓的情况）。 */
    app_stream_report(want_stream ? (stream_ok ? 1 : 2) : 0);

    if (g_pending_slot >= 0 && g_pending_slot < g_count) {
        if (ok) {
            /* ---- 从回复里抠动作 ----
             * 模型要"做"一件事时，会在正文里夹一段 [[ACT:...]]。
             * 这里把它解析出来、并从正文里剥掉：用户看到的还是人话，
             * 而动作走确认屏（三道闸的第三道，实现在 sc_confirm.c）。
             *
             * 缓冲放静态区：CHAT_REPLY_MAX 是 2KB，叠加在 send 路径的
             * 栈上不合适（这条路径的栈深已经很有名了）。 */
            static char clean[CHAT_REPLY_MAX];
            /* ★ 2026-12-18：req 挪到静态区 —— ACT_TEXT_MAX 涨到 8KB 之后
             * 它整个结构体 8KB+，放栈上等于给这条本来就深的调用链再加一座山。 */
            static ActionReq req;
            ActionId    act;

            /* ★ 解析之前先把**当前**等级喂进去（2026-12-04）。
             *   动作里的绝对路径是"能不能通过"的判据，而这个判据属于等级 ——
             *   等级在设置屏随时可改，所以每次解析前刷新，而不是开机时算一次。 */
            actions_set_level(app_cfg()->security.current_level);
            act = actions_parse(res.reply, clean, sizeof clean, &req);

            /* ★ 非流式那条路没有回调可分股，思考内容得在这里补进槽位。
             * 流式那半边由 on_delta 直接写进同一个字段。
             *
             * 判空放在这里：`res` 是 static，chat_completion 每轮会清，
             * 所以"这一轮没思考"就是空串 —— 空串不该把上一轮的思考留下来。 */
            /* ★ 2026-12-27：流式期间 on_delta 已经把思考写进**动态缓冲**（无上限）。
             *   res.reasoning 仍是 8KB 固定缓冲（ChatResult 内）—— 只在"这条还没
             *   收到任何思考"时拿它兜底（典型是非流式回退那条路），
             *   否则会用截断版覆盖掉流式收到的完整版。 */
            if (res.reasoning[0] && g_msgs[g_pending_slot].think_len == 0) {
                msg_think_set(g_pending_slot, res.reasoning);
                text_changed(g_pending_slot);
            }

            /* ★ 2026-10-30 用户要的"代码块要框起来"：在**文本层**给围栏内的
             * 每一行加左侧竖条（▍），而不是绘制时画矩形 —— 这条消息的高度
             * 是另一趟 wrap_count 算的，只画框会让两趟行数不一致，
             * 直接表现是滚动错位（比没有框严重）。 */
            /* ⚠️ 2026-10-30 暂时**不接** decorate：
             *   接上之后 CC 趟的「复制代码」变红（点第 5 行没有任何反应），
             *   而存档里的文本并没有被加上竖条 —— 说明这条 clean 不是
             *   最终落进 g_msgs 的那一份（流式另有一条路径）。
             *   在搞清楚"哪一份文本才是真的"之前不硬接：宁可没有框，
             *   也不要一个偶发失效的复制按钮。 */
            push_reply_chunks(clean, g_pending_slot);

            if (res.stopped) {
                /* ★★ 2026-12-05：**被叫停的这一轮不执行动作**（B-23）。
                 *
                 *   动作仍然"解析"（上面那句 actions_parse），因为要把
                 *   [[ACT:...]] 从正文里剥掉 —— 那是给机器看的标记，
                 *   不该显示在屏幕上。但**绝不执行**：
                 *   用户按 B 的意思是"别继续了"，这时候弹一张确认屏，
                 *   等于让他刚拒绝的东西又回来问一遍。
                 *   半截回复里出现的动作也未必是模型最终想做的。 */
                app_note("chat: stopped by user, action ignored (act=%d)", (int)act);
            } else if (act == ACT_ASK) {
                /* 提问不是"要动系统"，不该走确认屏（那屏是给不可逆动作用的）。
                 * 直接切下屏选项页。 */
                snprintf(g_ask_q, sizeof g_ask_q, "%s", req.question);
                snprintf(g_ask_opts, sizeof g_ask_opts, "%s", req.options);
                g_ask_sel = 0;
                app_note("ask: q=%d bytes opts=%s",
                         (int)strlen(g_ask_q), g_ask_opts);
            } else if (act != ACT_NONE) {
                /* ★★ 2026-12-27：**白名单外的动作，根本不推确认屏。**
                 *
                 *   用户报的大 bug 原话：「AI 想做一个动作，弹一个提示框说那个
                 *   任务不在白名单内，然后返回，对话流也被切断了……就算是
                 *   L4、L3 也不该弹出这种东西啊。」
                 *
                 *   为什么原来那条路必然断链：确认屏对这类动作只有「返回」一个
                 *   按钮（can_allow() 为假），按下去 `app_pop()` —— 既不回灌
                 *   结果也不置 auto_continue。退回对话屏后模型既不知道"上一步
                 *   失败了"，也没有下一轮请求，多步任务就停在那里。
                 *
                 *   而这一屏本来就**不该出现**：确认屏的语义是"它要做一件
                 *   有风险的事，你批不批"。一个根本不会执行的动作没有可批的
                 *   东西 —— 弹屏只是让用户替模型的笔误做决定。
                 *
                 *   现在改成对话内联一条步骤卡（MSG_ACTION），并且照拒绝那样
                 *   三口齐下：回灌结果（说清哪个动作名不认得）、审计留痕、
                 *   自动续跑 —— 模型拿到这句话就能改对名字重发。
                 *
                 *   注意判据用 shared 的 actions_can_run()，与确认屏同一个答案。
                 *   以前这里只有隐含的"未知就弹屏"，两份判断必然走偏。 */
                if (!actions_can_run(act)) {
                    char note[160], ev[200];
                    const char *as = req.actname[0] ? req.actname : "?";

                    snprintf(note, sizeof note, S(S1057), as);
                    app_act_result_store(note);

                    snprintf(ev, sizeof ev, S(S1058), as);
                    app_act_event_set(ev);

                    actions_audit("DENY", &req, "动作不在白名单内，未执行");
                    push_act_event();       /* 步骤卡进对话流（不进上下文） */

                    /* 这条日志是**唯一**能证明"回灌那句话真的进了缓冲"的证据。
                     * 确认屏那条路有 store_result() 帮忙记（它在日志里留 120 字节
                     * 的头），对话屏这条内联路没有 —— 而这一趟要验的恰恰是
                     * "模型下一轮能不能看到自己写错了什么"。不记就验不到，
                     * 只能靠界面截图猜（截图看不出 system 消息里有什么）。 */
                    app_note("act result(%d B): %s", (int)strlen(note), note);
                    app_note("action: unknown '%s' -> inline notice + continue", as);

                    app_auto_continue_set(true);
                    auto_continue();
                    return;
                }

                actions_set_pending(&req);
                g_action_ready = true;
                app_note("action: parsed %s name=%s",
                         actions_verb(act), req.name[0] ? req.name : "-");

                /* ★ 2026-12-20：file.write 写 HTML → 对话里补一条代码框消息
                 *   （带「▶ 运行」）。用户要的就是"像现代 AI 智能体那样把
                 *   生成的网页/代码框出来，滚到它就能点运行"。 */
                if (act == ACT_FILE_WRITE && name_is_html(req.name) &&
                    req.text[0])
                    push_html_card(req.name, req.text,
                                   g_pending_slot >= 0 && g_pending_slot < g_count
                                       ? g_msgs[g_pending_slot].ts
                                       : (unsigned)time(NULL));
            }
        } else {
            /* 显式截断拷贝，不用 snprintf：错误文案比槽位长是正常情况 */
            size_t n = strlen(res.error);
            if (n > CHAT_AITXT - 1)
                n = CHAT_AITXT - 1;
            memcpy(g_msgs[g_pending_slot].text, res.error, n);
            g_msgs[g_pending_slot].text[n] = '\0';
            text_changed(g_pending_slot);
            /* 失败提示不是"AI 说过的话"。不排除掉的话，下一轮它会带着
             * 上一轮的错误信息一起发出去 —— 模型可能顺着那句编下去。 */
            g_msgs[g_pending_slot].skip = true;
        }
    }
    g_pending_slot = -1;

    if (ok) {
        /* 记住服务端给的会话 id，下一句就接着它聊。
         * 少了这一步，豆包每句都在服务端开一个新会话 ——
         * 症状是它回答「我看不到你上一个任务」，而本地明明连着。 */
        if (res.conversation_id[0]) {
            snprintf(g_conv_id, sizeof g_conv_id, "%s", res.conversation_id);
            app_note("chat: conv=%s", g_conv_id);
        }

        /* 状态行报的是**实际走的路**，不是配置里想要的 ——
         * 显示"流式"却其实退回非流式，就是 M6 之前那个撒谎的翻版。
         *
         * ★ 2026-12-05：被叫停时**这句话必须是最后一句**（B-23）。
         *   否则它会像以前那样被"HTTP 200 + N 字节"覆盖掉，
         *   用户永远看不到"是你自己按停的"。 */
        if (res.stopped)
            app_status_set(S(S1014), (int)strlen(res.reply));
        else if (chat_offline())
            app_status_set(S(S0125), (int)strlen(res.reply),
                           stream_ok ? S(S0126) : "");
        else
            app_status_set(S(S0127), res.http_code,
                           (int)strlen(res.reply),
                           stream_ok ? S(S0126)
                                     : (want_stream ? S(S0128) : ""));
        app_note("chat: ok provider=%s http=%d len=%d stream=%d",
                 p->name, res.http_code, (int)strlen(res.reply),
                 want_stream ? (stream_ok ? 1 : 2) : 0);
    } else {
        /* 状态行只有 384px，理由的全文放进对话流里（w_wrap 会折行）。
         * 这里只报短句，别让版面护栏替我们收拾溢出。
         *
         * ★ 2026-12-06：这句现在**带着出路**（"按 X 重发"）。原来只说
         *   "发送失败 HTTP 400 · 原因见上屏"，用户看懂了失败，却不知道
         *   下一步能做什么 —— 而重打一段话在 3DS 上是要命的成本。
         *   一句话能同时说清"怎么了"和"按哪儿"，就别只说明前半截。 */
        app_status_set(S(S1020), res.http_code);
        app_note("chat: fail provider=%s http=%d %s", p->name,
                 res.http_code, res.error);
    }

    /* 成功回复 → **追加**一条。
     * ★ 这里原来调 save_history()，而它是 chatlog_open(false) 整份重写：
     *   "wb" 打开即清空，且只写内存里那 24 条 —— 长对话每次保存都在
     *   把更早的内容截掉。现在改成 append，磁盘上的历史只增不减。
     * 失败不追加：失败提示不是对话内容。 */
    if (ok) {
        if (!chatlog_append(false, res.reply,
                            g_pending_slot >= 0 && g_pending_slot < g_count
                                ? g_msgs[g_pending_slot].ts
                                : (unsigned)time(NULL)))
            app_note("chat: append(ai) FAILED len=%d", (int)strlen(res.reply));
        save_conv_id();

        /* ★★ 2026-10-25 用户要求：「AI 发给我一段代码文件，现在的版本还不能
         *   直接让我点开测试。要能接收到，也能打开。」
         *
         *   做法：回复里每个 ``` 围栏块都写成一个独立文件，落在
         *   actions_dir()（sdmc:/3ds/aiconsole/out）—— 那是沙箱白名单里
         *   唯一允许写的目录，也正是「文件」格列的那个目录。
         *   所以写完不用额外刷新：切到「文件」格就看到，按 A 就能读内容。
         *
         *   ⚠️ 只写文件、**不执行**。模型给的代码是不是能跑、跑了会怎样，
         *      那是用户自己判断的事；本程序不替人按下执行键。 */
        {
            char names[160];
            int  nc = codebox_extract(res.reply, names, sizeof names);

            if (nc > 0) {
                app_status_set(S(S0978), nc, names);
                app_note("chat: codebox saved=%d [%s]", nc, names);
            }
        }
    }
}

/* ★ 现在对话页的输入走**我们自己的拼音 IME**（见键盘按钮 / Y 键），
 *   不再用系统 swkbd —— 3DS 的系统键盘没有中文拼音页，
 *   而 SWKBD_TYPE_WESTERN 在日版机器上还会关掉假名输入，中文打不出来。
 *   这个函数保留作**备用**：将来若要"长文本编辑/粘贴"这种整块替换的场景，
 *   swkbd 的分页/符号表比自绘键盘更省事。保留但暂时无调用点，
 *   2026-12-26：输入法底栏的「输入法切换」会调起它（系统输入法那一档）。 */
static void open_keyboard(void)
{
    SwkbdState swkbd;
    char buf[CHAT_TEXT];
    SwkbdButton btn;

    /* ★ swkbd 的第 4 参是**字符数**，而 buf 是按**字节**算的 CHAT_TEXT。
     * 一个汉字 3 字节 —— 传 CHAT_TEXT-1（=149）等于允许敲 149 个汉字
     * = 447 字节，直接写穿 150 字节的缓冲：
     *   · 若 libctru 按 bufsize 硬切 → 中文被劈成半个，下游 UTF-8 错位；
     *   · 若它不切 → 越界写栈。
     * 两种都是缺陷，所以按 3 字节/字符收紧：
     *   (150-1)/3 = 49 字 × 3 = 147 字节，稳在 150 以内（还留得下结尾符）。
     * 这与同文件 edit_phrase()（30 字 / 100 字节缓冲）是同一条规矩。 */
    swkbdInit(&swkbd, SWKBD_TYPE_WESTERN, 2, (CHAT_TEXT - 1) / 3);
    swkbdSetHintText(&swkbd, S(S0040));
    swkbdSetInitialText(&swkbd, g_input);

    btn = swkbdInputText(&swkbd, buf, sizeof buf);

    if (btn == SWKBD_BUTTON_CONFIRM) {
        snprintf(g_input, CHAT_TEXT, "%s", buf);
        app_status_set(S(S0130), (int)strlen(g_input));
    } else {
        app_status_set(S(S0131));
    }
}

/* --------------------------------------------------------------------------
 * 快捷短语的编辑
 *
 * 改的是**刚才被填进输入框的那一条**（g_qp_last），不是"列表里的第 N 条"——
 * 用户的心智是"我刚填进来那句不合适"，而不是"我要改第几项"。
 * 没填过就退回第 0 条。
 * ----------------------------------------------------------------------- */
static void edit_phrase(void)
{
    SwkbdState swkbd;
    char buf[PHRASE_MAX_LEN + 1];
    char cur[PHRASE_MAX_LEN + 1];
    SwkbdButton btn;
    int  n   = phrases_count();
    int  idx;

    if (n <= 0) {
        app_status_set(S(S0132));
        return;
    }

    idx = (g_qp_last >= 0) ? g_qp_last : 0;
    snprintf(cur, sizeof cur, "%s", phrases_at(idx));

    /* swkbd 的长度参数是**字符数**，而我们的上限是**字节数**。
     * 一个汉字 3 字节，所以 30 字符最多 90 字节，稳在 100 以内。
     * 直接传 PHRASE_MAX_LEN 会让用户敲 100 个汉字（300 字节）撑爆缓冲。 */
    swkbdInit(&swkbd, SWKBD_TYPE_WESTERN, 2, 30);
    swkbdSetHintText(&swkbd, S(S0133));
    swkbdSetInitialText(&swkbd, cur);

    btn = swkbdInputText(&swkbd, buf, sizeof buf);

    if (btn != SWKBD_BUTTON_CONFIRM) {
        app_status_set(S(S0134));
        return;
    }

    buf[PHRASE_MAX_LEN] = '\0';

    if (phrases_set(idx, buf)) {
        app_status_set(buf[0] ? S(S0135) : S(S0136), idx + 1);
        /* 列表变了，旧的下标不再可信 */
        g_qp_last = -1;
        g_qp      = 0;
    } else {
        app_status_set(S(S0137));
    }
}

/* 数一下有多少条"算数的"消息（跳过占位文案与错误提示） */
static int valid_msg_count(void)
{
    int n = 0;

    for (int i = 0; i < g_count; ++i)
        if (!g_msgs[i].skip && g_msgs[i].text[0])
            ++n;
    return n;
}

/* 把对话导到卡上，插电脑就能看。
 * 导的是"真的说过的话"—— 占位文案和错误提示不算对话内容。 */
static void export_history(void)
{
    char path[160];
    int  total = valid_msg_count();
    int  wrote = 0;

    if (total == 0) {
        app_status_set(S(S0138));
        return;
    }

    if (!chatlog_open(true, path, sizeof path)) {
        app_status_set(S(S0139));
        return;
    }

    for (int i = 0; i < g_count; ++i) {
        if (g_msgs[i].skip || !g_msgs[i].text[0])
            continue;
        chatlog_item(msg_mine(i), g_msgs[i].text, g_msgs[i].ts);
        ++wrote;
    }
    chatlog_close();

    /* 完整路径太长（SD:/3ds/aiconsole/chat_20261001_2245.txt），
     * 状态行只有 384px，说清"去哪儿找"就够。 */
    app_status_set(S(S0140), wrote);
    app_note("export: %s turns=%d", path, wrote);
}

/* ---- 思考块的开/合 ----
 *
 * 交互定成"左/右 翻到哪一条、点按钮 开最新那条"，是因为：
 *   · 上/下 已经被滚动占用（而且滚动是这里最要紧的动作）；
 *   · 上屏**不能触摸**（3DS 只有下屏能点），所以"点开"这件事
 *     只能落在下屏 —— 这就是那个「思考」按钮的来历。
 * 走到头再按一下 = 收起，比"另外找一个收起键"好找得多。 */
static bool any_think(void)
{
    for (int i = 0; i < g_count; ++i)
        if (g_msgs[i].think_len)
            return true;
    return false;
}

static bool think_find(int from, int dir, int *out)
{
    for (int i = from; i >= 0 && i < g_count; i += dir) {
        if (g_msgs[i].think_len) {
            *out = i;
            return true;
        }
    }
    return false;
}

/* ★★ 2026-12-27 第二轮：展开/收起改成**阅读浮层**（think_view_render），
 *   不再把思考正文内联进消息流 —— 所以这里不再 text_changed / reanchor
 *   （消息高度不变）。正在流式思考的那条打开时贴着尾巴看。 */
static bool think_is_live(int i)
{
    return i == g_live_slot && g_live_thinking;
}

static void think_step(int dir)
{
    int i;

    if (!any_think()) {
        app_status_set(S(S0141));
        return;
    }

    if (g_think_open >= 0 && think_find(g_think_open + dir, dir, &i)) {
        think_view_open(i, think_is_live(i));
    } else if (g_think_open >= 0) {
        think_view_close();          /* 走到头 = 收起 */
        app_status_set(S(S0142));
        return;
    } else if (think_find((dir > 0) ? 0 : g_count - 1, dir, &i)) {
        think_view_open(i, think_is_live(i));
    } else {
        return;
    }

    app_status_set(S(S0143), (int)g_msgs[g_think_open].think_len);
}

/* 点按钮：开/关**最新**那一条 —— 用户绝大多数时候关心的就是刚回的那句。 */
static void think_toggle_latest(void)
{
    int i;

    if (!any_think()) {
        app_status_set(S(S0141));
        return;
    }
    if (g_think_open >= 0) {
        think_view_close();
        app_status_set(S(S0142));
        return;
    }
    if (think_find(g_count - 1, -1, &i)) {
        think_view_open(i, think_is_live(i));
        app_status_set(S(S0144), (int)g_msgs[i].think_len);
    }
}

/* 把对话存下来（关掉再开还在）。
 * 只存最新的 CHATLOG_MAX_TURNS 条：模块那边也有同一道上限兜底，
 * 但"哪几条算最新的"只有这里知道。 */
/* 恢复历史用的回调：chatlog_load 逐条喂过来，直接塞进消息列表 ——
 * 不进任何中间数组（40 条 × 1KB 不值得为它再开一份）。 */
static void hist_cb(bool mine, const char *text, unsigned ts, void *user)
{
    (void)user;
    /* ★ **不要**在这里 `if (g_count >= CHAT_MAX) return;`。
     *   原来就是这么写的，而 chatlog_load 是**从头往下**喂的：
     *   文件里有 40 条、内存只放 24 条时，留下来的是**最旧的 24 条**，
     *   最近说的那些反而被挡在门外 —— 用户重启后看到满屏老对话，
     *   会以为"新的丢了"。push_msg 本来就有"满了挤掉最旧"的逻辑，
     *   交给它处理，留下的自然是最后 24 条。 */
    if (!mine) {
        /* ★ 2026-12-20：历史里存的模型原文还带着 [[ACT:...]]。
         *   以前恢复时原样显示 —— 重启后屏幕上是一串协议标记加整段 HTML。
         *   现在统一过一遍 actions_parse：剥掉标记只留正文；
         *   file.write 写 HTML 的那条顺手重建成「正文 + 代码框」两条消息
         *   （和刚生成时的样子一致，重启后也能看到代码框与运行按钮）。 */
        static char      hclean[CHAT_AITXT];
        static ActionReq hreq;
        ActionId         id = actions_parse(text, hclean, sizeof hclean, &hreq);

        if (id == ACT_FILE_WRITE && name_is_html(hreq.name) && hreq.text[0]) {
            if (hclean[0])
                push_msg_ts(MSG_AI, hclean, true, ts);
            push_html_card(hreq.name, hreq.text, ts);
            return;
        }
        if (hclean[0])
            push_msg_ts(MSG_AI, hclean, true, ts);
        return;
    }
    push_msg_ts(MSG_ME, text, true, ts);
}

void chat_reload_project(void)
{
    char slot[16];

    proj_slot(slot, sizeof slot);
    chatlog_set_slot(slot);

    /* 项目切到哪家，本轮就用哪家：同步掉进屏时缓存的 g_provider（key.txt 等），
     * 否则 chat_provider() 优先读 g_provider，会把刚选的项目 provider 盖掉。 */
    {
        const Project *ap = projects_at(projects_active());
        if (ap && ap->provider[0]) {
            snprintf(g_provider, sizeof g_provider, "%s", ap->provider);
            snprintf(g_model, sizeof g_model, "%s", ap->model);
        }
    }

    /* 消息表清空重建。不清的话新任务的历史会**接**在旧任务的后面，
     * 而那正是用户抱怨的现象（"换项目了但上屏没变"）。
     * ★ 2026-12-27：思考缓冲是堆上动态的，清空前先逐条 free（否则泄漏）。 */
    for (int i = 0; i < g_count; ++i)
        msg_think_clear(i);
    g_count       = 0;
    g_top_px      = 0.0f;
    g_think_open  = -1;
    g_pending     = false;
    g_pending_slot = -1;
    g_input[0]    = '\0';
    g_conv_id[0]  = '\0';

    int restored = chatlog_load(hist_cb, NULL);
    if (restored > 0)
        load_conv_id();
    reanchor();
    app_note("chat: project switch -> slot=%s restored=%d",
             slot[0] ? slot : "(default)", restored);
}

/* 删掉一个任务时，把**它那一份**历史一起收走（2026-10-24）。
 *
 * 由 sc_dock.c 的 proj_remove() 在 projects_remove() 成功后调用。
 *
 * 两件事必须一起做：
 *   ① 正文文件（chat_p<k>.json）—— chatlog_drop_slot 负责
 *   ② 会话 id 文件（chat_conv_p<k>.txt）—— 这里负责
 * 只挪正文不挪 id 的后果很隐蔽：项目丙的对话正文对上了，
 * 但 g_conv_id 还是乙的会话 id，于是"接着聊"接到的是乙在服务端的会话。
 *
 * 挪完立刻重载 —— 当前上屏显示的可能就是刚被删掉那个项目的内容。 */
void chat_drop_project(int idx, int total)
{
    char src[96];
    char dst[96];

    chatlog_drop_slot(idx, total);

    snprintf(dst, sizeof dst, "sdmc:/3ds/aiconsole/chat_conv_p%d.txt", idx);
    remove(dst);
    for (int k = idx; k + 1 < total; ++k) {
        snprintf(src, sizeof src, "sdmc:/3ds/aiconsole/chat_conv_p%d.txt", k + 1);
        snprintf(dst, sizeof dst, "sdmc:/3ds/aiconsole/chat_conv_p%d.txt", k);
        if (rename(src, dst) != 0) {
            remove(dst);
            rename(src, dst);
        }
    }

    app_note("chat: drop slot p%d (total was %d)", idx, total);
    chat_reload_project();
}

/* --------------------------------------------------------------------------
 * 动作做完之后，自动再跑一轮（2026-12-04）
 *
 * ★ 缺它的时候是什么样（用户原话："它问完问题后就不继续工作了"）：
 *   模型回一句"先去列一下 pkgs/ 里有什么"，带上 [[ACT:file.list]]，
 *   用户点允许 → 结果进了回灌缓冲 → **然后就没有然后了**。
 *   因为那份结果要被"下一轮请求"拼进 system 消息才到得了模型手里，
 *   而下一轮请求原来只有用户开口才会发生。模型那边看来：它说了话、
 *   什么都没等到，于是任务停在半路。
 *
 * ★ 这一轮不产生用户气泡、不写聊天记录：
 *   屏幕上该出现的证据已经有了（MSG_ACTION 那条"已执行…"），
 *   再补一条假装的用户发言，用户会以为自己在跟程序对话。
 * ----------------------------------------------------------------------- */
#define AUTO_CONT_MAX 8

static const char *auto_cue(void)
{
    /* 这句是**发给模型的指令**，不是界面文案，所以不走 i18n 表，
     * 跟界面语言走就行（和人设里那句 "Reply in English." 同一个道理）。 */
    return uistr_lang()
           ? "(auto) The previous action has finished; its result is in the "
             "system note above. Continue the task from there. Do not repeat "
             "the same action."
           : "（自动继续）上一步动作已完成，结果在上面的系统说明里。"
             "请接着完成任务，不要重复同一个动作。";
}

static void auto_continue(void)
{
    if (!app_auto_continue_take())
        return;

    /* 上一轮还在飞 / 正在识别：这一轮先不发。
     * 标记已经取走了，但结果**还在缓冲里**（只有真发出去才会被消费），
     * 所以用户下一次手动发消息时会一起带上 —— 不算丢。 */
    if (g_pending || asr_pending()) {
        app_note("auto: skip (busy pending=%d asr=%d)",
                 (int)g_pending, (int)asr_pending());
        return;
    }
    if (!chat_ready()) {
        app_note("auto: skip (not ready)");
        app_status_set(S(S0119));
        return;
    }
    if (g_auto_seq >= AUTO_CONT_MAX) {
        app_note("auto: stop at %d rounds", g_auto_seq);
        return;
    }
    ++g_auto_seq;

    snprintf(g_pending_text, CHAT_TEXT, "%s", auto_cue());

    /* 占位气泡照旧走 MSG_AI + in_ctx=false：请求回来时原地换成真内容。
     * 下标由 push 回报（B-20，同 do_send 那处）。 */
    g_pending_slot = push_msg(MSG_AI, S(S0120), false);
    g_pending = true;

    /* 状态行与手动发送说同一句话 —— 这一轮对用户来说就是"又在问了"。 */
    if (chat_offline())
        app_status_set(S(S0121));
    else
        app_status_set(app_cfg()->ai.stream ? S(S0122) : S(S0123));

    app_note("auto: continue #%d", g_auto_seq);
}

/* ★ 2026-12-20：把"动作结果"那条人话取出来放进对话流（并落一份 [act] 到历史）。
 *   原来这段只写在 chat_enter 里（从确认屏退回来时才会走到）；
 *   L5 自动执行不经过确认屏，所以抽出来两条路共用。 */
static void push_act_event(void)
{
    const char *ev = app_act_event_take();

    if (!ev)
        return;
    push_msg(MSG_ACTION, ev, false);
    {
        char line[ACT_RESULT_MAX + 32];

        snprintf(line, sizeof line, "[act] %s", ev);
        chatlog_append(false, line, g_msgs[g_count - 1].ts);
    }
    app_act_event_clear();
}

static void chat_enter(void)
{
    boot_mark("chat_enter", "begin");
    /* 请求进行中的心跳交给这一屏：这是"发出去之后还能翻看上文"的唯一入口
     * （见 chat_live_tick）。离屏时撤销，别的屏不该继承这个钩子。 */
    chat_set_tick(chat_live_tick, NULL);
    /* 滑轨回到"聊天"格，并把项目表/沙箱文件读一遍 ——
     * 用户可能刚在电脑上往 out/ 里放了东西。 */
    g_tab = 0;
    dockui_init();
    /* ★ 键盘格编辑的**就是**这条 g_input（2026-10-24）。
     *
     *   不绑的后果不是"不好用"，而是"改了看不见的东西"：键盘格有它自己的
     *   g_text，对话屏有 g_input，两边互不相识。于是那里打的字在上屏
     *   看得见、发出去却还是空的，而"送到对话"只能写一句"按 A 进对话继续"。
     *   绑上之后两处是**同一个缓冲**，不存在"同步"这一步，也就不会不同步。
     *
     *   解绑放在 leave（见 chat_leave）：本屏退出后那块内存在别处可能已经
     *   不是输入框了，留着指针就是悬空的。 */
    dockui_bind_text(g_input, sizeof g_input);
    /* 「选项」面板第 5 行「复制代码」由本屏提供实现（别的屏不该有这一行）。 */
    dockui_opt_set_copy(copy_has, copy_run);
    /* 第 6 行「回到底部」（2026-12-18）同理 —— 上屏滚到哪儿只有本屏知道。 */
    dockui_opt_set_jump(jump_at_bottom, jump_to_bottom);
    /* ★ 先定"这次是哪一份历史"，再读它（2026-10-24）。
     *   顺序反了就会读到上一个任务的记录 —— 而读出来的东西看起来完全
     *   正常（就是那个任务聊过的话），没有任何报错，只能靠"上屏没换"
     *   这种主观感受发现。 */
    {
        char slot[16];
        proj_slot(slot, sizeof slot);
        chatlog_set_slot(slot);
    }
    g_top_px  = 0.0f;
    g_pending = false;
    g_pending_slot = -1;
    g_live_slot = -1;
    g_live_len = 0;
    g_live_count = 0;
    g_live_trace = 0;
    g_live_snap = 0;
    g_live_thinking = false;
    g_think_open    = -1;   /* 思考阅读浮层：进屏是关着的 */
    g_think_follow  = false;
    g_think_off     = 0;
    g_qp_last = -1;         /* R 改的是"这次进屏刚填的那条" */

    /* 语音：进屏复位 + 现读配置。
     * micInit 内部有 inited 守卫，重复调用是安全的（不像 swkbd 那样
     * 进一次要退一次）。asr.txt 不在就用编译期默认那家，不是错误。 */
    g_rec = false;
    g_zl_prev = false;
    g_touch_arm = false;
    g_asr_armed = false;
    voice_init();
    asr_load_file(ASR_CFG_PATH);
    /* ★ 2026-10-23：原先这里**无条件** app_status_set(S0104)，
     *   而 S0104 是「麦克风不可用 · 诊断见 status.txt」——
     *   于是每次进对话屏，状态行都会摆着一句"麦克风不可用"，
     *   哪怕麦克风好得很。用户看到这行只会得出"语音坏了"的结论。 */
    if (!voice_available()) {
        app_note("voice: mic unavailable rc=%d", voice_mic_rc());
        app_status_set(S(S0104));   /* 只有**真的**不可用才说这句话 */
    }

    /* 每次进屏重新读一遍短语文件：用户可能刚在电脑上改过它，
     * 而对话屏是它唯一被用到的地方。 */
    phrases_load();

    /* Key 每次进屏都现读：用户随时可能在管理屏切换，或在电脑上改文件。
     * 来源优先级：仓库激活条目 > key.txt（老习惯兼容） > 无。 */
    const KeyEntry *ks = keystore_active();
    if (ks && ks->key[0]) {
        snprintf(g_key, sizeof g_key, "%s", ks->key);
        snprintf(g_provider, sizeof g_provider, "%s", ks->provider);
        snprintf(g_model, sizeof g_model, "%s", ks->model);
        g_have_key = true;
    } else {
        CredFile cf;
        const Project *ap = projects_at(projects_active());
        g_have_key = credfile_scan(&cf);
        snprintf(g_key, sizeof g_key, "%s", cf.key);
        if (ap && ap->provider[0] &&
            provider_find(ap->provider)->fmt == PROVIDER_FMT_DOUBAO) {
            /* 项目绑了豆包：凭据是登录态而不是 key.txt，别让 key.txt 把服务商盖回去 */
            snprintf(g_provider, sizeof g_provider, "%s", ap->provider);
            snprintf(g_model, sizeof g_model, "%s", ap->model);
        } else {
            snprintf(g_provider, sizeof g_provider, "%s", cf.provider);
            snprintf(g_model, sizeof g_model, "%s", cf.model);
        }
    }

    /* 这里**曾经**有一道守卫：钥匙来源的 provider 与 config.ai.provider 不一致时
     * 就把这把钥匙作废，理由是"用户在服务目录选的那家才算数"。
     *
     * 它确实修好了「服务目录选了豆包却还在用 DeepSeek」——
     * 但那是**用错了方法**。真正的修法在 sc_providers.c 的 do_pick()：
     * 服务目录切换时会同步 Key 仓库（切到有条目��家就切激活，没有就清激活），
     * 所以走 UI 切完两边本来就一致，守卫没有存在的必要。
     *
     * 而它带来的**回归**是实打实的（2026-10-05 全量回归 R/M/N/S 四趟红）：
     * 验收夹具 stage_demo() 正是靠写 keys.json（provider=demo）来切离线演示的，
     * 不动 config —— 于是被守卫作废，对话屏真出网，
     * demo 的内置剧本（含 pkg.install 动作）根本没跑，解析不出动作。
     * 真实用户里"在 Key 屏直接切 provider"这条用法也会被同样打断。
     *
     * 教训：**一个守卫不能只验它要修的那条路通不通，还得验它没堵住别的路。**
     * 当时只验了"豆包能被选中"，没跑全量回归，于是代价是四个趟次一起红。 */

    if (g_count == 0) {
        /* 先看卡上有没有存过对话。有就恢复 —— 关掉再开还能接着聊，
         * 这是"多轮上下文"真正有价值的前提：上下文得能活过重启。 */
        int restored = chatlog_load(hist_cb, NULL);
        int oversize = chatlog_oversize_count();

        if (restored > 0) {
            app_note("chat: restored=%d oversize=%d", restored, oversize);
            /* 正文恢复了，服务端会话 id 也得跟着回来 ——
             * 否则"接着聊"只是看着像，豆包那边其实已经在新会话里失忆了。 */
            load_conv_id();
            app_note("chat: conv_id=%s", g_conv_id[0] ? g_conv_id : "(空，下一句新建)");
            /* 有被截短的条目就直说。不说的话，用户看到的就是一条
             * "话说到一半就没了"的记录，还以为是自己当初就那么说的。
             * 缓冲按这条文案的全角宽度 + 余量给：给小了编译器会
             * 报 -Wformat-truncation（它按最坏情况算 %d 要 11 字符）。 */
            if (oversize > 0) {
                char warn[128];
                snprintf(warn, sizeof warn,
                         S(S0145), oversize);
                push_msg(MSG_SYS, warn, false);
            }
        } else if (chat_offline()) {
                            push_msg(MSG_SYS, S(S0146),
                     false);
        } else if (chat_ready()) {
            push_msg(MSG_SYS, S(S0147),
                     false);
        } else if (chat_provider()->fmt == PROVIDER_FMT_DOUBAO) {
            /* 豆包缺的是**登录态**，不是 Key。提示必须指向"去哪登录"——
             * 照搬下面那句"还没有 API Key"的话，用户会去找一个
             * 豆包根本不存在的 Key，而且怎么找都找不到。 */
                            push_msg(MSG_SYS, S(S0148),
                     false);
        } else {
                            push_msg(MSG_SYS, S(S0149),
                     false);
        }
    }

    /* ★ 动作结果进对话列表（**不进上下文**，in_ctx=false）：
     *   这是"各个任务在干什么"最直白的那一层 —— 列表里有一条专门的记录，
     *   颜色和徽章都和对话内容不一样（同时落一份 [act] 到历史，见 push_act_event）。 */
    push_act_event();

    /* 状态行要同时交代"用哪家"和"凭据状态"。离线演示时把它明说出来 ——
     * 这是唯一能解释"为什么没 Key 也能发"的地方。
     * 豆包那支一样要分开：它的凭据是登录态，写"缺 Key"是错的信息。 */
    if (chat_offline())
        app_status_set(S(S0150));
    else if (chat_provider()->fmt == PROVIDER_FMT_DOUBAO)
        app_status_set("%s · %s", chat_provider()->name,
                       chat_ready() ? S(S0151) : S(S0152));
    else
        app_status_set("%s · %s", chat_provider()->name,
                       g_have_key ? S(S0153) : S(S0154));
    boot_mark("chat_enter", "done provider=%s key=%d",
              chat_provider()->name, (int)g_have_key);
    app_note("chat: provider=%s model=%s",
             chat_provider()->name, chat_provider()->default_model);

    /* ★ 从确认屏回来 = 刚刚执行过一个动作，结果在回灌缓冲里等着。
     *   放在 chat_enter 的**最后**：前面那些复位（g_pending/g_pending_slot）
     *   都不能把这一轮的占位冲掉，顺序反过来就是一发出去就被清空。 */
    auto_continue();

    /* 弹窗不留到下一次进来：上个会话开着环的弹窗就退出，
     * 再进来时屏幕会被一个不属于当前状态的弹窗盖住。 */
    g_ctx_open = false;
}

/* --------------------------------------------------------------------------
 * 上下文用量环 + 点它的弹窗
 *
 * 环回答一个问题："这一次发出去，会带多少字节上下文、离 4KB 上限多远"。
 * 而且必须在**发送前**就画得出来（用户打字时就想看），所以只能是预估。
 *
 * 预估能和实际对上的原因：前缀走 chatapi 的 build_prefix，历史挑选走
 * collect_turns / ctx_pick_start，system 消息走 build_sysprompt ——
 * 全是 do_real_send / build_request **正在用的同一份代码**，不是照着抄
 * 一遍公式。抄一遍的后果是"预估绿、实际红"而用户看不出来。
 *
 * ⚠️ 已知缺陷（2026-10-18 定位，未修）：AGENT.md 手册整份（约 21.7KB）
 *    会拼进 system_prompt，而 req_body 只有 4KB。于是 used 一开始就超
 *    预算、历史永远 0 条、请求体在 ~4095B 处被静默截断。修好之前，
 *    这个环把超标**如实显示成满环 + 弹窗报警** —— 不粉饰，也不静默。
 *    三个修法方向记在 shared/chatapi.h「关于请求体装不下这件事」。
 * ----------------------------------------------------------------------- */

/* 环可不可画：只有真走 chatapi 请求体的服务商才画。
 * 离线演示（本地剧本）与豆包（自己的 samantha 接口）都不经过
 * build_request —— 对它们而言"上下文用量"这个概念不存在，
 * 画一个恒为 0 的环是在演示用户面前撒谎。 */
static bool ctx_ring_visible(void)
{
    const ProviderDef *p = chat_provider();

    return !chat_offline() && p->fmt != PROVIDER_FMT_DOUBAO;
}

/* 估算节流：150ms 才算一次。估一次要拼 22KB 的 system 消息、再对全部
 * 历史跑一遍挑选 —— 每帧算会把流式上屏的帧率再砍一刀（那条路径本来就
 * 紧张，M6 为此已经专门做了折行缓存）。环是个慢变量：一次发送之内它的
 * 变化本来就看不出来，0.15 秒的滞后换来每帧零开销，划算。 */
#define CTX_RING_REFRESH_MS 150

static ChatCtxEst g_ring_est;
static u64       g_ring_at;      /* 上一次重算的时刻（ms，osGetTime） */

static void ctx_ring_refresh(void)
{
    /* 两个静态区都与发送路径的那两份**分开**：渲染可能在流式回调里发生，
     * 共用一个缓冲的话，"发送途中被界面改掉"这种事就有了入口。 */
    static char sp[CONFIG_MAX_PROMPT + CONFIG_MAX_MEMORY
                   + AGENTDOC_MAX + ACT_RESULT_MAX + 160];
    static ChatTurn turns[CHAT_CTX_TURNS];
    const char *adoc = NULL;
    u64 now = osGetTime();
    int  n, keep, from;

    if (now - g_ring_at < CTX_RING_REFRESH_MS)
        return;
    g_ring_at = now;

    /* consume=false：只读，**不擦**动作结果。
     * 真消费的话，环每 150ms 就把上一轮的动作结果擦掉一次，
     * 等真发送时模型反而收不到 —— 而这种 bug 在屏上完全看不出来。 */
    build_sysprompt(sp, sizeof sp, &adoc, false);

    /* 历史按"当前输入框"估：user_text 取 g_input，对应真发送时那句
     * g_pending_text（翻译模式的前缀在发送前一刻才拼，环用原文已经
     * 够说明问题，且不会因此和实际差出一个量级）。 */
    n = collect_turns(g_count, turns);

    /* 上下文轮数上限：与 do_real_send 同一个字段、同一种裁法 */
    keep = app_cfg()->ai.context_turns;
    from = (n > keep) ? (n - keep) : 0;

    chat_ctx_estimate(g_model[0] ? g_model : NULL,
                      reply_max_tokens(),
                      sp, turns + from, n - from,
                      g_input, &g_ring_est);
}

/* 环形填充，**不用三角函数逐像素算**（每环只算一次 cosf/sinf）。
 *
 * 推导（屏幕坐标：x 右、y 下；12 点方向 = (0,-1)，顺时针扫）：
 *   已用区 = 从 12 点顺时针转 2πf 的扇形。设 θ = 2πf，
 *   终点方向 T = (sinθ, -cosθ)，起点 B = (0,-1)，E = cosθ·dx + sinθ·dy。
 *     · f ≤ 0.5（θ ≤ π）：扇形是 B、T 张成的**凸锥**，点 p 在锥内
 *       ⟺ p 在 B 的顺时针侧（dx ≥ 0）且在 T 的逆时针侧（E ≤ 0）。
 *     · f > 0.5：已用区是"大半圆"，其补集（未用）才是小锥，
 *       ⟺ filled ⟺ !(dx ≤ 0 && E ≥ 0)。
 *     · f ≤ 0 / f ≥ 1 必须特判：θ=0 时 T 与 B 重合，锥没有面积，
 *       公式会退化成一条线，把整环分错类。
 * 四种比例（0/0.25/0.5/0.75）已离线逐点验证过；已知的 1px 瑕疵：
 * f > 0.5 时正 12 点方向那个边界像素会被判成"未用"（扇形起点那条射线
 * 上的点叉积为 0，落在 < 一侧）。一个像素，装饰性的，认了。 */
static void ctx_ring_draw(float frac)
{
    const float cx   = CTX_RING_CX;
    const float cy   = CTX_RING_CY;
    const float ro   = CTX_RING_R_OUT;
    const float ri   = CTX_RING_R_IN;
    const float ro2  = ro * ro;
    const float ri2  = ri * ri;
    /* 未用 = 浅；已用 = **更强的那一档**。白天用 ACC_DK（深青）满足
     * "用过的更深"；黑夜底下再谈"更深"是看不见的，那一侧的等价物是
     * 更亮更饱和，所以用 ACCENT。两个主题下"已用"都从背景里跳出来。 */
    /* 2026-12-28：画在页眉上 —— 亮色页眉(主色)上用深青轨+白环；
     * 暗色页眉(暗青)上用亮青轨+近白环。 */
    const RColor track = (w_theme_current() == W_THEME_DARK)
                         ? w_c(C_SLOT_ACCENT) : w_c(C_SLOT_ACC_DK);
    const RColor used  = (w_theme_current() == W_THEME_DARK)
                         ? w_c(C_SLOT_FG) : w_c(C_SLOT_BG);
    float theta = 0.0f, ct = 1.0f, st = 0.0f;
    int   x, y;

    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;

    if (frac > 0.0f && frac < 1.0f) {
        theta = 6.2831853f * frac;
        ct    = cosf(theta);
        st    = sinf(theta);
    }

    for (y = (int)(cy - ro); y <= (int)(cy + ro); ++y) {
        float dy = (float)y + 0.5f - cy;      /* 像素中心，别用角 */
        for (x = (int)(cx - ro); x <= (int)(cx + ro); ++x) {
            float dx = (float)x + 0.5f - cx;
            float d2 = dx * dx + dy * dy;
            float e;
            bool  on;

            if (d2 < ri2 || d2 > ro2)
                continue;                     /* 环带之外，不画 */
            e = ct * dx + st * dy;
            if (frac <= 0.0f)
                on = false;
            else if (frac >= 1.0f)
                on = true;
            else if (frac <= 0.5f)
                on = (dx >= 0.0f) && (e <= 0.0f);
            else
                on = !(dx <= 0.0f && e >= 0.0f);
            r_pixel((float)x + 0.5f, (float)y + 0.5f, on ? used : track);
        }
    }
}

/* 环上的百分比。预算见 chat_ctx_budget()（= REQ_BUDGET，请求体上限）。
 * 返回 0..100 的**整数**，够画环也够弹窗里那句"%d%%"。 */
/* 环上的百分比。
 *
 * ★★ 2026-12-09：分母改成**模型上下文窗口**（用户明确要求）。
 *
 *   原来分母是 chat_ctx_budget()（本机 40KB 请求体上限）—— 那是个**实现细节**，
 *   不是用户关心的东西：看到"用了 5%"会以为模型只用了 5%，实际上是我们自己的
 *   缓冲远小于模型窗口。更要命的是像 moonshot-v1-8k 这种 8K 窗口的模型，
 *   40KB 请求 ≈ 20K token **早就超了**，而旧算法还显示得很宽裕。
 *
 *   token 怎么估：UTF-8 字节 / 2。中文 3 字节 ≈ 1.5 token，英文 4 字节 ≈ 1 token，
 *   混合语料下 /2 是偏保守的那一档 —— 宁可提前亮红，也不要让人以为还有空间。
 *
 *   查不到窗口（custom / demo / 表里没有）就退回字节预算：
 *   两个数字总得有一个是真的，不能拿编出来的窗口算百分比。 */
static int ctx_ring_pct(void)
{
    int win = provider_ctx_tokens(chat_provider());

    if (win > 0) {
        int tk = g_ring_est.total / 2;

        if (tk >= win)
            return 100;
        return tk * 100 / win;
    }

    {
        int budget = chat_ctx_budget();
        int used   = g_ring_est.total;

        if (budget <= 0)
            return 0;
        if (used >= budget)
            return 100;
        return used * 100 / budget;
    }
}

/* ★ 2026-12-28：选项格页眉右侧的用量环 + 百分比（点它开用量弹窗）。
 *   刷新节流、预估口径都在 ctx_ring_refresh / ctx_ring_pct 里；
 *   这里只负责把它画到页眉上。 */
static void chat_ctx_ring_draw(void)
{
    char  buf[8];
    int   pct, tw;
    RColor fg = (w_theme_current() == W_THEME_DARK) ? w_c(C_SLOT_FG)
                                                    : w_c(C_SLOT_BG);

    /* 2026-12-27：不再常驻显示 —— 只在流式请求进行中（用量正在变化时）露出来，
     * 空闲时页眉保持干净；点它仍可打开用量弹窗。 */
    if (!ctx_ring_visible() || g_live_slot < 0)
        return;
    ctx_ring_refresh();
    pct = ctx_ring_pct();
    ctx_ring_draw((float)pct / 100.0f);
    snprintf(buf, sizeof buf, "%d%%", pct);
    tw = text_width(buf);
    r_text(&(Rect){ CTX_RING_CX - 14.0f - (float)tw, 4.0f, (float)tw, 16, 0 },
           buf, fg);
}

/* 把 token 数写成"人读的量级"：262144 → 262K，1048576 → 1.0M。
 * 用户要看的是"1M 上下文 / 256K 上下文"这种说法，不是六位数。 */
static void fmt_tok(int n, char *out, size_t cap)
{
    if (n >= 1000000)
        snprintf(out, cap, "%d.%dM", n / 1000000, (n % 1000000) / 100000);
    else if (n >= 1000)
        snprintf(out, cap, "%dK", n / 1000);
    else
        snprintf(out, cap, "%d", n);
}

/* ★ 一键压缩上下文（2026-12-10 用户要的）。
 *
 * 压的是什么：把**最老的那些对话**标成 skip —— 下次请求不再带它们，
 * 下次请求体立刻变小。**屏幕上不动一条**：删消息是另一个操作，
 * 用户想回看刚才聊的东西时，压缩不该把屏幕也擦掉。
 *
 * 为什么留 8 条而不是全清：全清之后模型连"你刚才在说什么"都不知道，
 * 下一句会答非所问，看起来像程序坏了。留最近 8 条是"还能接上话"的下限。 */
static int ctx_compress(void)
{
    const int keep = 8;
    int from = g_count - keep;
    int n = 0;

    if (from <= 0)
        return 0;
    for (int i = 0; i < from; ++i) {
        if (!g_msgs[i].skip) {
            g_msgs[i].skip = true;
            ++n;
        }
    }
    /* 让环马上重算：把节流时刻清零，下一次渲染就重新估算 */
    g_ring_at = 0;
    return n;
}

/* 弹窗：两块屏的内容区整块盖住（密码门弹窗同一形状，理由见
 * sc_settings.c 的 draw_konami_top：320×240 上留边的对话框会露出
 * 被盖住内容的半列字，整块盖住才干净）。
 *
 * 内容分两屏：上屏讲"这是什么 + 预估值"，下屏放数字与"上一条实际
 * 发了多少"—— 预估与事实并排给，用户自己看得出对不对得上。 */
static void ctx_popup_top(void)
{
    const Rect box = { 0, 26, R_TOP_W, 172, 0 };
    char        line[64];
    int         pct = ctx_ring_pct();

    w_panel(&box, w_c(C_SLOT_BG), w_c(C_SLOT_ACCENT));

    w_center(200.0f, 44.0f, S(S0901), w_c(C_SLOT_ACC_DK));

    /* 第一行：有窗口就按 token 说话（用户问的是"模型还剩多少"），
     * 没窗口（custom / demo）才退回字节 —— 两种口径都写明单位，别混着讲。 */
    {
        int win = provider_ctx_tokens(chat_provider());

        if (win > 0) {
            char a[16], b[16];

            fmt_tok(g_ring_est.total / 2, a, sizeof a);
            fmt_tok(win, b, sizeof b);
            snprintf(line, sizeof line, S(S1026), a, b, pct);
        } else {
            snprintf(line, sizeof line, S(S0902),
                     g_ring_est.total, chat_ctx_budget(), pct);
        }
    }
    w_center(200.0f, 70.0f, line, w_c(C_SLOT_FG));

    snprintf(line, sizeof line, S(S0903),
             g_ring_est.sys_bytes, g_ring_est.n_turns, g_ring_est.user_bytes);
    w_center(200.0f, 92.0f, line, w_c(C_SLOT_MUTED));

    /* ★ 2026-12-09：把"分母是谁"直接写在屏上。
     *   这个环的百分比是按**本机 40KB 请求体上限**算的，不是模型的上下文窗口 ——
     *   不写清楚，用户看到"用了 5%"会以为模型只用了 5%，进而怀疑数字是假的。
     *   要按模型窗口算就得给每家登记窗口大小，那是拿没查证的数字骗人，不做。 */
    w_center(200.0f, 118.0f, S(S1025), w_c(C_SLOT_FAINT));

    /* 触到上限要说出来：那条请求的内容被截断了（见 chatapi.h 的已知缺陷），
     * 而这正是用户点开这个弹窗最该知道的事。 */
    if (chat_last_request_capped())
        w_center(200.0f, 134.0f, S(S0908), w_c(C_SLOT_WARN_DK));

    w_center(200.0f, 152.0f, S(S0906), w_c(C_SLOT_MUTED));
    w_center(200.0f, 170.0f, S(S0907), w_c(C_SLOT_FAINT));
}

static void ctx_popup_bottom(void)
{
    const Rect box = { 0, 26, R_BOT_W, 182, 0 };
    char        line[64];

    w_panel(&box, w_c(C_SLOT_BG), w_c(C_SLOT_ACCENT));

    w_center((float)R_BOT_W / 2.0f, 44.0f, S(S0901), w_c(C_SLOT_ACC_DK));

    /* 上一条**实际**发出去的字节数。0 = 还没发过（演示与豆包不走
     * build_request，永远是这个值，所以那句文案要分开）。 */
    if (chat_last_request_len() > 0) {
        snprintf(line, sizeof line, S(S0904), chat_last_request_len());
        w_center((float)R_BOT_W / 2.0f, 70.0f, line, w_c(C_SLOT_FG));
    } else {
        w_center((float)R_BOT_W / 2.0f, 70.0f, S(S0905), w_c(C_SLOT_MUTED));
    }

    w_wrap(42.0f, 96.0f, 236.0f, S(S0906), w_c(C_SLOT_MUTED), text_line_h());

    /* 压缩按钮：只在"确实有老消息可压"时才可用 —— 灰掉的按钮
     * 比一个按了没反应的按钮诚实。 */
    {
        int live = 0;

        for (int i = 0; i < g_count; ++i)
            if (!g_msgs[i].skip)
                ++live;

        w_button(&CTX_CMP_BTN, S(S1027),
                 (live > 8 ? W_BTN_NORMAL : W_BTN_DISABLED)
                 | (app_touch_on(&CTX_CMP_BTN) ? W_BTN_PRESSED : 0));
    }

    w_button(&CTX_POP_BTN, S(S0233),
             W_BTN_PRIMARY | (app_touch_on(&CTX_POP_BTN) ? W_BTN_PRESSED : 0));

    w_center((float)R_BOT_W / 2.0f, 192.0f, S(S0234), w_c(C_SLOT_FAINT));
}

/* 「思考强度」旋钮：四档循环（关→低→中→高→关）。
 * 从设置屏搬过来的那个控件（R_ROW_THINK 已删），行为照抄它：
 *   · 改完**立刻落盘**：这一项决定下次请求往接口里塞什么参数，
 *     不落盘的话用户退出再进来又回到默认，会以为没生效。
 *   · 不做"这家不支持就拒绝改"：档位存在 config 里，切到支持思考的
 *     服务商自然就生效（按钮在不支持时不画，但值不被锁）。
 * 按钮可见性见 CHAT_BTN_TLVL 上方注释（provider_think_capable()）。 */
static void cycle_think_level(int delta)
{
    AppConfig *c = app_cfg();
    int want = c->ai.thinking + (delta > 0 ? 1 : -1);

    if (want < CONFIG_THINK_OFF)  want = CONFIG_THINK_HIGH;
    if (want > CONFIG_THINK_HIGH) want = CONFIG_THINK_OFF;
    c->ai.thinking = want;
    app_cfg_save_now();
    app_status_set(S(S0581), thinking_name(want));
}

static void chat_rail_draw(void);

static void render_top(void)
{
    /* ★ 2026-10-28 字号可调：阅读区按设置放大（只影响正文，不动按钮/表格）。
     * 缩放是全局状态 —— 这里开，画完必须关回 100，否则别的屏跟着变大。 */
    r_text_scale_set(app_text_scale());

    const float x = (float)W_TOP_MARGIN;
    const float w = (float)W_TOP_USABLE;

    /* ★★ 2026-12-27 用户要求：「选项/键盘/项目/文件」滑轨挪到**上屏最上面的蓝带子**
     *   上，把原来蓝带子上的标题标志（「对话」/「翻译」和服务商名）去掉。
     *   好处：下屏被自绘输入法整屏接管时，上屏蓝带子上的滑轨依然在，
     *   用户随时知道自己当前在哪一格、按 L/R 切到了哪。 */
    w_top_header("", NULL);

    float bottom = (float)W_TOP_CONTENT_B;

    /* ★ 2026-12-04：像素滚动（见 g_top_px 的注释）。
     *
     *   内容整列从 W_TOP_CONTENT_Y + g_top_px 开始往下排，g_top_px 为负
     *   就是"已经往上翻了多少"。翻多少像素由摇杆/十字键直接决定，
     *   不再有"换一条消息"这种整块跳跃。
     *
     *   超出阅读区的上下两端交给裁剪框（下面 r_clip_push）——
     *   上的部分原来会画进标题条（真机上字压住 "AI Agent" 那一行）。 */

    /* ★ 2026-12-20：本帧「运行」按钮状态从零算（画到在阅读区里的
     *   HTML 代码框头行时才置真；滚出视野就自然没了）。 */
    g_run_shown = false;
    g_code_vis  = -1;
    g_run_label[0] = '\0';
    g_run_path[0] = '\0';

    r_clip_push(&(Rect){ 0.0f, (float)W_TOP_CONTENT_Y, (float)R_TOP_W,
                         (float)(W_TOP_CONTENT_B - W_TOP_CONTENT_Y), 0 });
    /* ★★ 2026-12-18：每条消息的 y **由累计高度直接算出来**，不再把
     *   上一条绘制后的 y 传给下一条。
     *
     *   原来写成 `msg_layout(i, x, y, ..., true, &y)` —— 用"画出来的
     *   落点"当"下一条的起点"。只要绘制高度和 msg_lines() 数的行数
     *   差一行（徽章拼行时代就会差），错位就会往后**逐条累积**，
     *   表现就是滚动后两条消息的字压在一起（真机顶上那两行叠印）。
     *   行数只有一份来源（msg_lines），绘制落点也从它推 —— 就算某条
     *   画得比数得多一行，也只会朝**自己下方**溢出一行，不会拖垮
     *   下一条的位置。 */
    {
        float off = 0.0f;
        float top = (float)W_TOP_CONTENT_Y;

        for (int i = 0; i < g_count; ++i) {
            float h  = (float)(msg_lines(i) * text_line_h());
            float yi = top + g_top_px + off;

            off += h;

            /* 整条都在阅读区上方：跳过不画（也就不必逐行裁）。
             * 这一支必须用"底边是否已经越过顶线"判，不能用 y < 顶线 ——
             * 一条长消息的头在屏幕上、身子在屏幕上方时，y 本来就是负的。 */
            if (yi + h <= top)
                continue;
            if (yi > bottom)
                break;
            /* ★ 2026-12-28：我说的话铺一条浅青底带（AI 回复仍白底），
             *   一眼分出谁在说；只画底色，不改高度/滚动。 */
            if (g_msgs[i].kind == MSG_ME)
                r_rect(&(Rect){ 0.0f, yi - 2.0f, (float)R_TOP_W, h, 0 },
                       w_c(C_SLOT_ACC_LT));
            msg_layout(i, x, yi, w, true, NULL);
        }
    }
    r_clip_pop();

    /* ★★ 2026-12-27 第二轮：思考的两个浮层都画在内容之上、**不进消息排版** ——
     *   所以思考怎么流都不会改变行数、不会触发滚动。
     *   （顺序：阅读浮层优先；小窗只在流式思考且没点开浮层时画。） */
    if (g_think_open >= 0)
        think_view_render();
    else if (g_live_thinking && g_live_slot >= 0)
        think_win_render();

    /* ★ 2026-12-04：删掉「…（上翻看更早）」这条浮层提示。
     *   它压在内容区底部、跟着每一帧重画，读长回复时像一块擦不掉的水印；
     *   而"上面还有内容"这件事，用户看内容被截在一半就已经知道了 ——
     *   提示的是一个人人都会自己发现的交互，代价却是常驻遮挡。 */

    /* 上屏最下端 = 状态行（成功/失败/正在请求都在这里）。
     * 第二个参数曾经是「上屏读对话 · 下屏写你要说的」，已删 ——
     * 那是给开发者看的结构说明，不是状态，每帧还占着位置。
     * 现在放的是**发现的提示**：环可见时才写"点环看上下文用量"。
     * 不写这一句，用户永远不知道那个环可以点；而离线演示与豆包
     * 不画环（ctx_ring_visible），那句对它们也不出现 ——
     * 提示一个不存在的交互比不提示更糟。 */
    /* 流式期间页脚右侧改成「[B] 取消」—— 这是唯一能停下来的地方，
     * 不写在屏上就没人知道（主循环这时是阻塞的，见 live_flush 的注释）。 */
    {
        char foot2[32];
        const char *f2 = "";

        if (g_live_slot >= 0) {
            /* 思考阅读浮层开着时 B 先收浮层（见 chat_live_tick），提示要跟着改 */
            snprintf(foot2, sizeof foot2, "[B] %s",
                     g_think_open >= 0 ? "收起思考" : S(S0288));
            f2 = foot2;
        }
        w_top_footer(app_status(), f2);
    }

    /* 弹窗开着：上屏内容整块盖住（面板 {0,26,400,172}，形状理由见
     * ctx_popup_top 上方注释）。正常内容**照画** —— 盖住它是弹窗的
     * 事，而"盖不住"会立刻看出来；反过来"漏画了正常内容"要等关掉
     * 弹窗才暴露，那种错更难抓。 */
    if (g_ctx_open)
        ctx_popup_top();

    /* 滑轨压在最上面一层，蓝带子上始终可见（不被正文/弹窗盖住）。 */
    chat_rail_draw();
}

/* ------------------------------------------------------------------ 下屏滑轨
 *
 * ★ 为什么滑轨在**对话页**而不是独立屏：
 *   聊天时想换模型、看产出文件、打中文，都不该先退出对话再进一个"工作台"。
 *   所以滑轨常驻对话页下屏，6 格：选项 / 键盘 / 项目 / 文件 / 浏览 / 状态。
 *
 *   ★ 2026-10-25 加第 6 格「状态」：帧率、主循环占用、内存的实时图。
 *     这些数字平时藏起来，但"为什么卡"这个问题必须有个地方能当场看。
 *     ⚠️ 这几格标签是**硬编码中文**（历史遗留，见下方注释）——
 *        44px 的格子放不下英文单词，改成 S() 会在英文界面下溢出。
 *   第 0 格是聊天本身（输入框与发送按钮），1~4 交给 dock_ui 组件。
 *
 * 几何（与 dock_ui.h 的约定对齐，别自己另算一套）：
 *   按钮行  y 124..160
 *   滑轨    y 168..198   （5 格 × 56 + 4 间隙 × 4 = 296）
 *   提示    y 202
 *   页脚    y 214..240
 */
/* 上屏蓝带子（高 W_TOP_HEADER_H=22）内的 6 格滑轨：
 *   6×62 + 5×3 = 387，在 400 宽上居中（左右各 6.5px），y=2..19 不压底部分隔线。 */
#define CHAT_RAIL_N    6
#define CHAT_RAIL_Y    2.0f
#define CHAT_RAIL_H   17.0f
#define CHAT_RAIL_W   62.0f
#define CHAT_RAIL_GAP  3.0f

/* ★ 2026-10-23 用户要求：「把聊天那一页改成选项，加入一些可以及时控制的选项」。
 *
 *   第 0 格原来的作用只是"收起面板"（回到纯输入框视图），
 *   而那块地皮正是对话时最想快速改设置的地方 —— 现在给它内容：
 *   思考强度 / 上下文轮数 / 回复长度 / 回答语言，改完立刻生效。
 *
 *   ⚠️ 输入与发送现在只走「键盘」格。第 0 格不再画输入框，因为
 *      4 行选项 + 输入框 + 发送按钮在 320×240 上挤不下（算过：
 *      滑轨占到 42，剩下 198px 只够 4×26 + 一行提示）。 */
static const char *const CHAT_RAIL_LABEL[CHAT_RAIL_N] = {
    "选项", "键盘", "项目", "文件", "浏览", "状态",
};

static Rect chat_rail_rect(int i)
{
    Rect r;
    const float total = CHAT_RAIL_N * CHAT_RAIL_W + (CHAT_RAIL_N - 1) * CHAT_RAIL_GAP;
    r.x = ((float)R_TOP_W - total) * 0.5f + (float)i * (CHAT_RAIL_W + CHAT_RAIL_GAP);
    r.y = CHAT_RAIL_Y;
    r.w = CHAT_RAIL_W;
    r.h = CHAT_RAIL_H;
    return r;
}

/* 画在**上屏蓝带子**上（不是下屏！上屏不能触摸，滑轨只由 L/R 肩键切换）。
 * 配色按蓝底（浅主题青底、深主题暗青底）保证对比度：选中格是亮色药丸 + 深字，
 * 未选中是蓝底上的白字，选中态一眼就能认出来。 */
static void chat_rail_draw(void)
{
    const bool dark = (w_theme_current() == W_THEME_DARK);
    const RColor unsel_fg = dark ? w_c(C_SLOT_FG) : w_c(C_SLOT_BG);
    const RColor sel_bg   = dark ? w_c(C_SLOT_FG) : w_c(C_SLOT_BG);
    const RColor sel_fg   = dark ? w_c(C_SLOT_ACC_DK) : w_c(C_SLOT_ACCENT);

    for (int i = 0; i < CHAT_RAIL_N; ++i) {
        Rect  r   = chat_rail_rect(i);
        const bool sel = (i == g_tab);
        int   tw  = text_width(CHAT_RAIL_LABEL[i]);
        RColor fg = sel ? sel_fg : unsel_fg;

        if (sel)
            r_rect(&r, sel_bg);
        r_text(&(Rect){ r.x + (r.w - (float)tw) / 2.0f, r.y + 0.5f,
                        (float)tw, 16, 0 }, CHAT_RAIL_LABEL[i], fg);
    }
}

/* ★★ 2026-12-18：切滑轨格后的统一善后（prev 是切之前的格）。
 *
 *   以前每个切格点各写各的：十字键那两处只刷「项目」格，L/R 和点滑轨
 *   又刷"任何面板格"。于是用十字键切进「文件」时列表还是旧的 ——
 *   AI 刚用 file.write 写出来的文件根本列不出来，得再按 Y 手动刷。
 *   现在全部走这一个函数：
 *     · 进任何面板格：dockui_init()（重读任务表 + 重扫 out/ 文件列表）；
 *     · 进「浏览」格（g_tab==4）：dockui_browse_latest() —— 自动打开
 *       AI 最新的 HTML。用户要的正是"做出 HTML 后点『浏览』直接能看"。
 *   重画由调用方负责（主循环每帧渲染；请求中的心跳路径另调 live_flush）。 */
/* ★★ 2026-12-27：进「键盘」格 = **直接展开自绘输入法**。
 *
 *   旧的那一页键盘面板（拼音 / 英文键盘 / 清空 / 送到对话 四个按钮）删掉了：
 *   它和现在的输入法是同一件事，只是多绕一页。用户原话：
 *   「为什么既有这个页面，又有这个页面？两个同样的入口」。
 *   现在滑轨上的「键盘」格和 Y 键只有一个落点：这套输入法本身。 */
static void chat_ime_enter(void)
{
    dockui_ime_bind(g_input, CHAT_TEXT);
    dockui_ime_open_mode(DOCKUI_IME_MODE_ZH);
    dockui_ime_allow_send(true);        /* 必须在 open 之后（open 会复位它） */
    app_status_set("中文输入法：打字母出候选，Y 发送");
    app_note("chat: ime open");
}

static void chat_tab_after(int prev)
{
    /* 切出「键盘」格时若自绘输入法还开着，必须收起 —— 否则底屏被 IME 整屏
     * 占着，顶屏滑轨却已经显示「项目/文件」，上下屏对不上（L/R 切格踩过）。 */
    if (g_tab != 1 && dockui_ime_active())
        dockui_ime_close();
    if (g_tab == prev || g_tab <= 0)
        return;
    dockui_init();
    if (g_tab == 4)
        dockui_browse_latest();
    else if (g_tab == 1)
        chat_ime_enter();
}

/* 语音开关的绘制。**只在键盘格调用**（见 render_bottom 的 g_tab == 1）。
 *
 * 位置沿用页眉右侧那块（CHAT_BTN_MIC 就是按这个位置算的）——
 * 键盘格页眉写的是「键盘」，标题占 x10..40，右侧 236..310 本来就空着。
 * 换成键盘格以后它离"拼音/英文键盘/清空/送到对话"这四个输入相关的键
 * 更近，语义上是**同一组**：都是"怎么把字弄进输入框"。 */
static void chat_voice_button_draw(void)
{
    char mic_lbl[24];
    int  mic_flags = W_BTN_NORMAL;

    if (!voice_available()) {
        snprintf(mic_lbl, sizeof mic_lbl, S(S0163));
        mic_flags = W_BTN_DISABLED;
    } else if (g_asr_armed) {
        snprintf(mic_lbl, sizeof mic_lbl, "%s", S(S0164));
        mic_flags = W_BTN_PRIMARY;
    } else if (g_rec) {
        int ms = voice_ms();
        /* 按钮上只给整秒。旧格式「录 %d.%ds」实测 69px，而按钮
         * 可用宽只有 70-6=64 —— 把标签推过界的正是十分位那一对数字。
         * 0.1 秒的精度没有丢：状态行 S0166 仍是 %d.%d 格式。 */
        snprintf(mic_lbl, sizeof mic_lbl, S(S0165), ms / 1000);
        mic_flags = W_BTN_PRIMARY;
        /* 每帧刷新：状态行那句（含音量条）是"麦克风到底有没有进声"的
         * 即时回显。时长涨不等于有声音 —— 全静音的时候它照样在涨。 */
        app_status_set(S(S0166), voice_bar(voice_rms()), ms / 10, ms % 10);
    } else {
        snprintf(mic_lbl, sizeof mic_lbl, "%s", S(S0167));
    }
    if (app_touch_on(&CHAT_BTN_MIC))
        mic_flags |= W_BTN_PRESSED;
    w_button(&CHAT_BTN_MIC, mic_lbl, mic_flags);
}

/* 点按语音按钮的统一动作（页眉「按住ZL说话」和输入法内「语音」钮共用）。 */
static void chat_mic_tap(void)
{
    if (!g_rec && asr_pending()) {
        app_status_set(S(S0107));
        vlog("mic tap ignored: asr busy");
        return;
    }
    vlog("mic tap rec=%d", g_rec ? 1 : 0);
    if (g_rec) { g_touch_arm = false; voice_finish(); }
    else       { voice_begin(); g_touch_arm = true; }
}

/* 自绘输入法展开时的语音入口：固定在第三排字母（zxcvbnm 右端到 x=264）
 * 右边的空位 (266..310, y=124..150)，不碰内容框、不压候选字、不挤底栏。
 * 让人在打字界面也能一眼看到语音键并点按开关（ZL 肩键同样可用）。 */
static const Rect CHAT_MIC_IME = { 266.0f, 124.0f, 44.0f, 26.0f, 0 };

static void chat_ime_voice_btn_draw(void)
{
    const char *lbl;
    int flags = W_BTN_NORMAL;

    if (!voice_available()) { lbl = S(S0163); flags = W_BTN_DISABLED; } /* 无麦 */
    else if (g_asr_armed)   { lbl = "识别";   flags = W_BTN_PRIMARY; }
    else if (g_rec)         { lbl = "录音";   flags = W_BTN_PRIMARY; }
    else                    { lbl = "语音"; }
    if (app_touch_on(&CHAT_MIC_IME))
        flags |= W_BTN_PRESSED;
    w_button(&CHAT_MIC_IME, lbl, flags);
}

/* 页眉右侧的「思考 ▼/▶」：上屏有思考内容时才画（没有就不画 ——
 * 画一个点了没反应的键比不画更坏）。
 * ★ 2026-12-27：它现在是**唯一**的思考展开入口（点它 = 开/关完整思考浮层）。 */
static void chat_think_button_draw(void)
{
    char lbl[24];

    if (!any_think())
        return;
    snprintf(lbl, sizeof lbl, S(S0162), g_think_open >= 0 ? " ▼" : " ▶");
    w_button(&CHAT_BTN_THINK, lbl,
             (g_think_open >= 0 ? W_BTN_PRIMARY : W_BTN_NORMAL) |
             (app_touch_on(&CHAT_BTN_THINK) ? W_BTN_PRESSED : 0));
}

/* 换下一条常用短语，填进输入框。
 *
 * ★ 2026-10-24 抽成函数并在**每个格子**都接上（见 chat_handle）。
 *   原先它只挂在第 0 格那条路上，而发送挪到键盘格之后，用户想"用短语发一条"
 *   就得：键盘格 → 左回选项格 → SELECT → 右去键盘格 → Y。
 *   绕三下才能发一句现成的话，比手打还慢 —— 那就等于把短语功能废了。
 *   短语填的是**同一条**输入框（键盘格也在编辑它），所以在哪一格按都一样。
 *   唯一让位的是项目格：那里的 SELECT 是"删掉这个任务"，不能抢。 */
static void chat_fill_phrase(void)
{
    int n = phrases_count();

    if (n <= 0) {
        app_status_set(S(S0173));
        return;
    }
    /* 列表长度可能变小（用户按 R 删掉了一条），所以每次都夹一次 ——
     * 只靠 %n 也能防越界，但那样删到只剩一条时会停在"永远是第 0 条"，
     * 再按 SELECT 换不动，看着像卡了。夹一次就回到轮换的语义。 */
    if (g_qp < 0 || g_qp >= n)
        g_qp = 0;

    g_qp_last = g_qp;
    snprintf(g_input, CHAT_TEXT, "%s", phrases_at(g_qp_last));
    g_qp = (g_qp_last + 1) % n;
    app_status_set(S(S0174));
}

/* ★ 最下行操作指引（2026-10-23 用户要求：「最下行给出操作指引」）。
 *
 *   为什么抽成函数：这段逻辑**两处要用** —— 输入框视图（g_tab==0 的老路）
 *   与面板格（g_tab>0）。抽之前它只挂在输入框那条路上，而那条路现在
 *   走不到了（第 0 格由选项面板接管、其余格由面板接管），结果面板格的
 *   页脚**根本没人画**：看到的是上一帧残留的像素。
 *
 *   这种"看着有内容、其实没人画"的现象在截图里完全正常 —— 它一直是
 *   旧的那一行（S0170，265px），直到有人去改它才会暴露。所以验收里
 *   "页脚会变"这条判据必须**在面板格上测**，光看第 0 格会永远通过。
 *
 *   原来的底部栏是**一句固定文案**（[A] 发送 [Y] 键盘 [SELECT] 短语
 *   [ZL] 说话），而那时键位是另一套；现在十字键接管了"下屏"、摇杆接管了
 *   "上屏滚动"，再挂着一行不完整的旧键位只会误导。所以改成**轮播**：
 *   一次说一条，几秒自动换下一条，循环。
 *
 *   为什么必须轮播而不是排成一行：底屏可用宽 300px = 18 个全角字，
 *   而"十字键切格 / 上下选行 / 摇杆滚上屏 / A 发送 / Y 键盘 / ZL 语音 /
 *   SELECT 短语 / B 返回 / X 配 Key"这一整套，最短写法也要 325px
 *   —— 硬排一行的结果是右边缘裁掉半个字，而裁掉的恰好是最后一句话的
 *   结尾，看起来像程序没写完整。
 *
 *   顺序是**按用到的频率**排的：先讲方向键与摇杆（每次都要用），
 *   再讲发送/键盘/语音，最后才是 B 与 X 这类偶尔用的。
 *
 *   ★★ 2026-10-24：**发送这一条按格子分开讲**。
 *   用户定的分工是「A 在选项格=改值、发送放在键盘格」，于是
 *   "A 发送"这句话在哪个格都不对了：
 *     · 键盘格：A = 改文字，Y = 发送
 *     · 选项格：A = 改值（它自己的页脚 S0963 已经这么写了）
 *     · 项目/文件/浏览：A 是"打开/应用/进入"，Y 是刷新/新建
 *   所以键盘格单独一套（含发送那条），其余格用一套**处处成立**的。
 *   把发送那条写进公共那套，就等于在四个格里有三个说谎 ——
 *   而"屏上写着但按不出来"比不写更坏。
 *
 *   没配 Key 时不提发送 —— 按了也发不出去，先把人引到配 Key 上。
 *   豆包那支也不提 Key：它的凭据是登录态，写"配 API Key"会让人去找
 *   一个豆包根本没有的东西。这两条与轮播是**并列**的替换关系。
 */
static void chat_footer_hint(void)
{
    /* 状态页没有"行"可选，那些键位提示在这里全是错的
     * （[↑↓] 选这一格的行 —— 这一格根本没有行）。
     * 宁可空着，也不要指一条走不通的路。 */
    if (g_tab == 5)
        return;

    if (chat_ready()) {
        /* ★ 为什么是一张**函数内静态**表 + 懒加载，而不是文件级 const 数组：
         *   S() 展开成 uistr(id)（运行时查表），不是编译期常量，
         *   放不进静态初始化器。而每次渲染都重建一遍数组又太浪费
         *   （w_bot_footer_roll 靠**指针身份**判断"换没换组"，数组
         *   每帧换个地址会让轮播永远停在第 0 条）。
         *   所以这里只初始化一次，地址恒定。
         *
         * ⚠️ 两张表的**地址必须不同**（本就是两个数组），否则轮播会把
         *   "换了一组"误判成"同一组"，序号不归零。 */
        static const char *HINT_KBD[8];     /* 键盘格：有发送这一条 */
        static const char *HINT_GEN[7];     /* 其余格：处处成立的七条 */
        static bool hint_init;
        if (!hint_init) {
            hint_init = true;
            /* 键盘格：顺序按**用到的频率**，发送放第一条 ——
             * 进了这一格，最想干的通常就是"把这段字发出去"。 */
            HINT_KBD[0] = S(S0958);     /* Y 发送 · A 改文字 */
            HINT_KBD[1] = S(S0956);     /* ←→ 切格 · ↑↓ 选行 */
            HINT_KBD[2] = S(S0957);     /* 摇杆滚上屏 */
            HINT_KBD[3] = S(S0959);     /* ZL 说话 */
            HINT_KBD[4] = S(S0960);     /* SELECT 换短语 */
            HINT_KBD[5] = S(S0961);     /* B 返回 · X 配 Key */
            HINT_KBD[6] = S(S0962);     /* L/R 也能切格 */
            HINT_KBD[7] = S(S1009);     /* START 消息操作（重发/重生成/清空） */

            /* 其余格：不提 A/Y —— 它们每一格的语义都不一样，
             * 由各自的格子自己讲（选项格有自己的 S0963）。 */
            HINT_GEN[0] = S(S0956);
            HINT_GEN[1] = S(S0957);
            HINT_GEN[2] = S(S0959);
            HINT_GEN[3] = S(S0960);
            HINT_GEN[4] = S(S0961);
            HINT_GEN[5] = S(S0962);
            HINT_GEN[6] = S(S1009);     /* 同上：这一条不分格，哪一格都成立 */
        }
        if (g_tab == 1)
            w_bot_footer_roll(HINT_KBD, 8, 3200);
        else
            w_bot_footer_roll(HINT_GEN, 7, 3200);
    } else {
        /* 没配 Key（或豆包）：只给一条，不轮播 —— 这时候"怎么聊"不是问题，
         * "怎么连上"才是，多讲键位反而把那一句关键指引淹掉。 */
        w_bot_footer(chat_provider()->fmt == PROVIDER_FMT_DOUBAO
                         ? S(S0171) : S(S0172));
    }
}

/* 把 "是|否|随便" 拆开取第 i 项（越界返回 NULL）。 */
static const char *ask_opt(int i)
{
    const char *p = g_ask_opts;
    int         k = 0;

    while (p && *p) {
        const char *bar = strchr(p, '|');
        size_t      n   = bar ? (size_t)(bar - p) : strlen(p);

        if (k == i) {
            /* ★★ 2026-12-05：缓冲从"一个 64 字节"改成**8 槽轮转**（B-33）。
             *
             *   原来只有一个 static out[64]：① 单个选项超过 63 字节就被
             *   静默截断 —— 而模型给的选项常常是一整句中文（UTF-8 一个字
             *   3 字节，20 字就 60 字节），截断后还可能劈开一个多字节字符，
             *   屏上是半截话 + 乱码；② 如果调用方同时持有两个指针
             *   （渲染 + 命中测试），后一次调用会把前一次的字符串改掉。
             *
             *   8 槽轮转同时解决两件事：容量放到 160（比 g_ask_opts 整串
             *   128 还大，单个选项不可能再被截），且界面同时持有 4 个指针
             *   （选项上限就是 4）不会被覆盖。
             *
             *   ⚠️ 返回值仍然是**静态区**：调用方只在当帧使用，不要存起来
             *   跨帧比较 —— 那是这个接口的约定，不是这次的改动引入的。 */
            static char out[8][160];
            static int  turn;
            char       *o = out[turn++ & 7];
            size_t      m = n < sizeof out[0] - 1 ? n : sizeof out[0] - 1;

            memcpy(o, p, m);
            o[m] = '\0';
            return o;
        }
        if (!bar)
            break;
        p = bar + 1;
        ++k;
    }
    return NULL;
}

static int ask_opt_count(void)
{
    int n = 1;

    if (!g_ask_opts[0])
        return 0;
    for (const char *p = g_ask_opts; *p; ++p)
        if (*p == '|')
            ++n;
    return n > 4 ? 4 : n;
}

/* 把第 i 项填进输入框，并**直接发出去**（2026-12-04 改）。
 *
 * 原来只填不发，让人再按一次 Y 才算回答。真机上这一段是这样过的：
 * 模型问一句 → 下屏弹出选项 → 用户点一项 → 输入框里出现那几个字 →
 * 还得再找"发送"键。一次提问要两次操作，中间还很容易以为已经发出去了
 * （屏上确实出现了自己"说过"的字）。
 *
 * 模型给的选项本来就是一句完整的回答，不需要再编辑；要改的话，
 * 选完之后它会作为一条普通用户消息留在对话里，跟手动发的一模一样。 */
static void ask_choose(int i)
{
    const char *o = ask_opt(i);
    size_t      n;

    if (!o)
        return;
    n = strlen(o);
    if (n >= CHAT_TEXT)
        n = CHAT_TEXT - 1;
    memcpy(g_input, o, n);
    g_input[n] = '\0';
    g_ask_opts[0] = '\0';
    g_ask_q[0]    = '\0';

    do_send();          /* 内部会校验"空/没配 Key/识别中"，失败就只给状态提示 */
}

/* 没有选项时"用键盘回答"：关掉选项页、直接切到键盘格。
 *
 * 必须清掉 g_ask_*：render_bottom 里选项页排在面板格**之前**，
 * 留着它下屏就永远被那一页盖着，人看不到键盘 ——
 * 表现出来就是"按了 A 没反应"，而其实格已经切过去了。 */
static void ask_to_keyboard(void)
{
    g_ask_opts[0] = '\0';
    g_ask_q[0]    = '\0';
    g_tab         = 1;              /* 面板 0 = 键盘（旧键盘页已删：直接展开输入法） */
    chat_ime_enter();
    app_status_set(S(S0161));
}

/* 选项按钮的矩形。**渲染与触摸命中共用这一张表。**
 * 早先两处各算一遍（56 + i*38），改任何一个数都会错位半格，
 * 而错位的表现是"点了没反应"——查起来极费劲。 */
static Rect ask_btn_rect(int i)
{
    Rect r = { (float)W_BOT_MARGIN, 90.0f + (float)i * 31.0f,
               (float)W_BOT_USABLE, 28.0f, 0 };

    return r;
}

static void render_ask(void)
{
    const int n = ask_opt_count();

    w_bot_header(S(S0984));                       /* 「提问」 */

    /* ★ 提问内容本体必须画出来（2026-12-04 用户要求：
     *   "他问我的时候，我希望能自动弹出来他提问我内容"）。
     *
     *   原来这里只有一句固定的「它想确认一件事，请选一项」，g_ask_q 只在
     *   日志里出现过 —— 用户看到一个选项页，却不知道它在问什么，
     *   只能回头猜上屏那段回复，而回复往往已经滚出屏幕了。
     *
     *   占**固定 3 行**、多的裁掉（r_clip）：选项按钮的位置必须是个常数。
     *   按实际高度排的话，渲染和触摸命中会各算一次、算出两个不同的 y，
     *   表现出来就是"点按钮点了没反应"——最难查的那一类错位。 */
    if (g_ask_q[0]) {
        r_clip_push(&(Rect){ 0.0f, (float)W_BOT_CONTENT_Y, (float)R_BOT_W,
                             (float)(TEXT_LINE_H * 3), 0 });
        w_wrap((float)W_BOT_MARGIN, (float)W_BOT_CONTENT_Y,
               (float)W_BOT_USABLE, g_ask_q, w_c(C_SLOT_FG), TEXT_LINE_H);
        r_clip_pop();
    }

    if (n > 0) {
        for (int i = 0; i < n; ++i) {
            Rect        r = ask_btn_rect(i);
            const char *o = ask_opt(i);

            if (!o)
                break;
            w_button(&r, o, (i == g_ask_sel ? W_BTN_SELECTED : W_BTN_NORMAL)
                            | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
        }
        w_bot_footer(S(S1010));
    } else {
        /* 没有选项 = 它想要一句自由回答。
         * 这**不是**错误用法（`ask question=...` 单写完全合法），
         * 所以给一个"去键盘回答"的按钮，而不是干瞪着一片空白。 */
        Rect r = ask_btn_rect(0);

        w_button(&r, S(S0161),
                 W_BTN_NORMAL | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
        w_bot_footer(S(S0172));
    }
}

/* --------------------------------------------------------------------------
 * 消息操作（START）
 *
 * 三个"对着对话本身"的动作，原来都没有入口：
 *   · 重发 —— 发送失败后要重新打一遍那句话，而这恰恰是断网时最常做的事；
 *   · 重新生成 —— 回复不满意想看另一版，只能改一个字重发；
 *   · 清空 —— 想开新话题又不想新建任务，只能一条条等它被挤出去。
 *
 * 为什么是下屏整块菜单、而不是滑轨上第 6 格：滑轨那五格全是**输入手段**
 * （选项/键盘/项目/文件/浏览）。这三个动作的对象是上屏那段对话，
 * 混进滑轨会让人以为"切过去就能打字"。
 *
 * 为什么是 X：A 发送、B 返回、Y 键盘、SELECT 短语、L/R 与十字切格、ZL 说话，
 * 顺手的键只剩 X —— 它原来的活是"去配 Key"，那是一次性动作，挪进这个菜单。
 * **不能用 START**：main.c 把它当全局退出键，按下去是整个程序退出。
 * ----------------------------------------------------------------------- */
static bool g_more_open;
static int  g_more_sel;
/* 清空是不可撤销的，所以要点两下：第一下把这个按钮变成确认文案，
 * 第二下才真清。不做成独立确认弹窗 —— 那样"清空"要多按两个键，
 * 而这里真正需要防的只是手滑。 */
static int  g_more_arm;

/* ★★ 2026-12-20：HTML 代码框的「运行」按钮（下屏那颗可点的）。
 *
 *   上屏代码框头行画了「▶ 运行」徽标；那颗只有滚到它在阅读区里才出现。
 *   3DS 上屏不能触摸 —— 真正能"点"的那一颗画在下屏页眉右侧，只在
 *   g_run_shown 为真（上屏那颗完整可见）时出现，点了下屏直接切到
 *   「浏览」格打开这份 HTML。滑过/滚走 → 上下两颗一起消失。
 *
 *   放在紧挨着 g_more_open 之后：chat_run_click 要判 g_more_open，
 *   而 render_bottom（下一个使用者）也在它后面。 */
static Rect chat_run_btn_rect(void)
{
    int   tw = text_width(run_btn_text());
    float rw = (float)tw + 14.0f;
    /* 键盘格的页眉右侧是麦克风按钮（x=240..310）：运行按钮挪到它左边，
     * 否则两颗压在同一块地皮上 —— 一颗看得见点不到。 */
    float right = (g_tab == 1)
                  ? (CHAT_BTN_MIC.x - 4.0f)
                  : (float)(R_BOT_W - W_BOT_MARGIN);

    return (Rect){ right - rw, 3.0f, rw, 19.0f, 0 };
}

static void chat_run_btn_draw(void)
{
    Rect r;

    if (!g_run_shown || !g_run_path[0])
        return;
    r = chat_run_btn_rect();
    w_button(&r, run_btn_text(),
             W_BTN_PRIMARY | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
}

/* 点了「运行」：下屏切到「浏览」格，打开这张 HTML 卡片对应的文件。 */
static bool chat_run_click(void)
{
    Rect r;
    int  tx, ty;

    if (!g_run_shown || !g_run_path[0])
        return false;
    /* 模态面板（菜单/提问/拼音键盘/环弹窗）盖着下屏时，那颗按钮没画出来 */
    if (g_more_open || g_ask_q[0] || g_ask_opts[0] || dockui_ime_active() ||
        g_ctx_open)
        return false;
    if (!app_touch_down(&tx, &ty))
        return false;
    r = chat_run_btn_rect();
    if (!w_hit(&r, tx, ty))
        return false;

    {
        char path[200], label[80];

        snprintf(path, sizeof path, "%s", g_run_path);
        snprintf(label, sizeof label, "%s", g_run_label);
        g_tab = 4;                  /* 滑轨第 4 格 = 「浏览」 */
        dockui_init();
        dockui_browse_open(path, label);
        app_note("chat: run -> %s", label);
    }
    return true;
}

/* 2026-12-27：下屏页眉的「展开/收起」—— 代码/HTML 卡片默认折叠，
 * 点它切换当前可见那张（g_code_vis）。和「运行」并排；模态开着时不接客。 */
static const char *chat_code_btn_label(void)
{
    if (g_code_vis < 0 || g_code_vis >= g_count)
        return "展开";
    return g_msgs[g_code_vis].code_open ? "收起" : "展开";
}

static Rect chat_code_btn_rect(void)
{
    Rect  rr = { 0, 0, 0, 0, 0 };
    float tw = (float)text_width(chat_code_btn_label());
    float rw = tw + 16.0f;
    float right = (float)(R_BOT_W - W_BOT_MARGIN);

    if (g_run_shown && g_run_path[0]) {
        rr    = chat_run_btn_rect();
        right = rr.x - 4.0f;
    } else if (g_tab == 1) {
        right = CHAT_BTN_MIC.x - 4.0f;
    }
    return (Rect){ right - rw, 3.0f, rw, 19.0f, 0 };
}

static void chat_code_btn_draw(void)
{
    Rect r;

    if (g_code_vis < 0 || g_code_vis >= g_count)
        return;
    r = chat_code_btn_rect();
    w_button(&r, chat_code_btn_label(),
             W_BTN_SOFT | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
}

static bool chat_code_click(void)
{
    Rect r;
    int  tx, ty, i;

    if (g_code_vis < 0 || g_code_vis >= g_count)
        return false;
    if (g_more_open || g_ask_q[0] || g_ask_opts[0] || dockui_ime_active() ||
        g_ctx_open)
        return false;
    if (!app_touch_down(&tx, &ty))
        return false;
    r = chat_code_btn_rect();
    if (!w_hit(&r, tx, ty))
        return false;

    i = g_code_vis;
    g_msgs[i].code_open = !g_msgs[i].code_open;
    text_changed(i);
    reanchor();
    app_note("chat: code toggle #%d open=%d", i, (int)g_msgs[i].code_open);
    return true;
}


#define MORE_N 4

static const char *more_item(int i)
{
    switch (i) {
        case 0:  return S(S1000);
        case 1:  return S(S1001);
        case 2:  return S(S1002);
        default: return S(S1011);
    }
}

static int last_mine(void)
{
    for (int i = g_count - 1; i >= 0; --i) {
        if (msg_mine(i))
            return i;
    }
    return -1;
}

/* 上一次发送是不是**失败了**（2026-12-06）。
 *
 * 判据是"我说的话后面紧跟的那条，是 AI 槽位但不进上下文" ——
 * 失败提示正是这么写进去的（见 do_real_send 的 else 分支：原地覆盖占位槽
 * + skip=true）。成功时 push_reply_chunks 会把同一个槽的 skip 清成 false，
 * 动作结果是 MSG_ACTION，开场白是 MSG_SYS，都不会被误判。
 *
 * ★ 为什么**推导**而不是用一个"上次失败了"的全局标志：
 *   标志位要在新发送/切项目/清空会话/截断历史时各清一次，漏一处就会在
 *   很久以后按 X 时把一条陈年旧话又发一遍 —— 界面上完全看不出来，
 *   只有账单能看出来。推导出来的状态没有"忘记清"这回事。
 */
static bool last_send_failed(void)
{
    int idx = last_mine();

    if (idx < 0 || idx + 1 >= g_count)
        return false;
    return g_msgs[idx + 1].kind == MSG_AI && g_msgs[idx + 1].skip;
}

/* 从 idx 起（含）整段截掉，并把磁盘上的记录改写成同样的内容。
 *
 * 为什么必须连磁盘一起改：截掉的若是"失败的那轮"，磁盘上还留着那两行，
 * 下次进屏历史一读回来，用户会看到自己刚删掉的东西又出现了。
 * 也不能只 append —— 这里是"删内容"，只能整份重写。 */
static void truncate_from(int idx)
{
    if (idx < 0 || idx >= g_count)
        return;
    for (int i = idx; i < g_count; ++i)
        text_changed(i);
    g_count        = idx;
    g_pending      = false;
    g_pending_slot = -1;

    if (chatlog_open(false, NULL, 0)) {
        for (int i = 0; i < g_count; ++i) {
            if (g_msgs[i].skip || !g_msgs[i].text[0])
                continue;
            chatlog_item(msg_mine(i), g_msgs[i].text, g_msgs[i].ts);
        }
        chatlog_close();
    }
    reanchor();
}

/* 重发 / 重新生成共用一个动作：把最后那句我说的话再发一次。
 * 区别只在"什么时候允许"——重发只要说过话就行（失败后就是重试），
 * 重新生成要求下面还挂着一条回复（否则跟重发一模一样，写两个入口反而费解）。 */
static void resend(bool regen)
{
    int idx = last_mine();

    if (idx < 0) {
        app_status_set("%s", S(S1004));
        return;
    }
    if (regen && idx == g_count - 1) {
        app_status_set("%s", S(S1005));
        return;
    }
    {
        char txt[CHAT_TEXT];

        snprintf(txt, sizeof txt, "%s", g_msgs[idx].text);
        truncate_from(idx);
        snprintf(g_input, CHAT_TEXT, "%s", txt);
        app_status_set("%s", regen ? S(S1008) : S(S1007));
        app_note("chat: %s from #%d", regen ? "regen" : "resend", idx);
        do_send();
    }
}

static void clear_session(void)
{
    for (int i = 0; i < g_count; ++i)
        text_changed(i);
    g_count        = 0;
    g_top_px       = 0.0f;
    g_think_open   = -1;
    g_pending      = false;
    g_pending_slot = -1;
    g_live_slot    = -1;        /* 表都空了，不能再有任何下标指着它 */
    g_input[0]     = '\0';

    /* open(false) 用的是 "wb"：打开即清空，close 之后就是 0 字节 */
    if (chatlog_open(false, NULL, 0))
        chatlog_close();

    /* 会话 id 也要清：留着它续聊会接着服务端的旧上下文，
     * 用户明明按了"清空"，AI 却还记得刚才说的事。 */
    g_conv_id[0] = '\0';
    {
        char path[96];

        conv_path(path, sizeof path);
        remove(path);
    }
    reanchor();
    app_status_set("%s", S(S1006));
    app_note("chat: session cleared");
}

static void more_run(int sel)
{
    if (sel == 0) {
        resend(false);
    } else if (sel == 1) {
        resend(true);
    } else if (sel == 3) {
        /* 豆包没有 Key 可配 —— 直接去扫码登录。两处提示（底屏文案、进屏那句）
         * 写的都是"扫码登录"，这里送去 Key 教程就等于让用户按着提示走到错的地方。 */
        app_push(chat_provider()->fmt == PROVIDER_FMT_DOUBAO
                     ? SCREEN_DOUBAO : SCREEN_APIKEY);
    } else if (!g_more_arm) {
        g_more_arm = 1;
        app_status_set("%s", S(S1003));
        return;
    } else {
        clear_session();
    }
    g_more_open = false;
    g_more_arm  = 0;
}

static void render_more(void)
{
    w_bot_header(S(S0997));
    w_wrap((float)W_BOT_MARGIN, 30.0f, (float)W_BOT_USABLE,
           S(S0998), w_c(C_SLOT_MUTED), TEXT_LINE_H);

    for (int i = 0; i < MORE_N; ++i) {
        Rect        r = { (float)W_BOT_MARGIN, 56.0f + (float)i * 38.0f,
                          (float)W_BOT_USABLE, 34.0f, 0 };
        const char *lab = (i == 2 && g_more_arm) ? S(S1003) : more_item(i);

        w_button(&r, lab, (i == g_more_sel ? W_BTN_SELECTED : W_BTN_NORMAL)
                          | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
    }
    w_bot_footer(S(S0999));
}

static void render_bottom(void)
{
    /* 消息操作菜单：整屏归它（模态）。放在最前面 —— 它是用户刚按 START
     * 主动叫出来的，任何别的分支先接管都会让"按了没反应"。 */
    if (g_more_open) {
        render_more();
        return;
    }

    /* ★ 2026-12-28：上下文用量弹窗（模态）—— 旧版这一支埋在废弃的输入框
     *   视图里，弹窗根本画不出来。现在提到最前，选项格也能弹出。 */
    if (g_ctx_open) {
        ctx_popup_bottom();
        return;
    }

    /* AI 在等回答：整屏给提问页（用户要求"下屏自动切到它给的选项页"）。
     *
     * ★ 判据是 `q || opts`，不是只看 opts（2026-12-04 修）：
     *   只判 opts 时，模型写一句 `ask question=...`（不带选项）就**什么都不会弹**
     *   —— 它在等回答、屏幕却还是原来那格，用户根本不知道有事要回。 */
    if (g_ask_q[0] || g_ask_opts[0]) {
        render_ask();
        return;
    }

    /* 拼音键盘展开 → 整屏让给它（上屏蓝带子上的滑轨仍常驻；下屏补一颗语音钮） */
    if (dockui_ime_active()) {
        dockui_render_ime();
        chat_ime_voice_btn_draw();
        return;
    }
    /* ★ 第 0 格现在是「选项」：画四项即时控制（滑轨已挪到上屏蓝带子）。
     *   这条路必须在"g_tab > 0"之前判，否则 g_tab==0 会掉到下面的
     *   输入框视图去 —— 而输入框视图已经不再承担第 0 格的内容了。 */
    if (g_tab == 0) {
        w_bot_header(S(S0948));      /* 「选项」 */
        chat_ctx_ring_draw();        /* ★ 2026-12-28：页眉右侧用量环 + 百分比 */
        chat_think_button_draw();    /* 有思考内容时：页眉右侧「思考 ▶/▼」 */
        dockui_render_opt();
        chat_run_btn_draw();
        chat_code_btn_draw();         /* 上屏 HTML 代码框可见时才画（见 chat_run_click） */
        return;
    }

    /* 选的是滑轨上某一格 → 页眉 + 面板 + 滑轨 */
    if (g_tab > 0) {
        /* ★★ 面板格也要顶上那条页眉（2026-10-24 用户要求：
         *   「键盘/项目/文件 那些格子，顶上都要有一个蓝色条子，和选项一样」）。
         *
         *   原来只有第 0 格调了 w_bot_header，切到面板格时那条**当场消失**，
         *   下屏顶部变成一块裸背景 —— 看起来像"界面少画了一块"，
         *   而且面板内容自己不写名字（键盘格第一个字就是输入框），
         *   用户只能靠滑轨上那个小标签判断自己在哪一格。
         *
         *   位置：0..24（W_BOT_HEADER_H），滑轨 24..42，面板内容 54 起 ——
         *   正好把原来空着的那 24px 填上，不会挤到任何已有元素。
         *   键盘格右上角的语音按钮就画在 y=3、高 19，本来也是压在页眉这一条上的，
         *   和输入框视图的表现一致。 */
        w_bot_header(dockui_name(g_tab - 1));
        dockui_render(g_tab - 1);
        /* ★ 语音开关**只在键盘格出现**（g_tab == 1 → 面板 0 = 键盘）。
         *   用户原话："键盘页面才会出现语音开关，剩下页面都不出现"。
         *   理由也说得通：语音是**输入手段**，跟打字是一类的；
         *   项目/文件/浏览那几格是"看内容/改设置"，把麦克风放上去
         *   就是一块跟上下文无关的按钮，只会分散注意力。
         *   画在这里（而不是 dock 内部）是因为语音状态全在本文件的
         *   static 里，跨文件导出要连带把 g_rec / g_asr_armed 一起暴露出去。 */
        if (g_tab == 1)
            chat_voice_button_draw();
        chat_run_btn_draw();
        chat_code_btn_draw();
        chat_footer_hint();
        return;
    }

    const float x = (float)W_BOT_MARGIN;
    const float w = (float)W_BOT_USABLE;
    /* 环占着输入区右上角（x281..311），折行宽收到 268 —— 少 32px
     * ≈ 两个全角字，换来环不压字。环不画时（离线演示/豆包）用满宽。 */
    const float in_w = (ctx_ring_visible() && g_live_slot >= 0) ? CHAT_INPUT_W : w;
    const ProviderDef *p = chat_provider();
    /* 内容从 48 起：24..42 那一条是滑轨标签 */
    float y = 48.0f;

    /* 环的弹窗开着：这一屏整块归它（模态，见 g_ctx_open 的注释）。
     * 底部栏那句提示也**不画** —— 弹窗开着时按 A 是"返回"不是"发送"，
     * 留着"[A] 发送"就是指着一条走不通的路。 */
    if (g_ctx_open) {
        ctx_popup_bottom();
        return;
    }

    /* 标题用短名（S0156「对话」）：页眉右侧现在排着三个钮
     * （思考强度 / 思考 / 语音），坐标见各自上方的注释。
     * 旧标题 S0158「你要说的」是给整行输入框起的名字，如今这个页眉
     * 已经不只是输入框的标题了。 */
    w_bot_header(S(S0156));

    if (g_input[0]) {
        y = w_wrap(x, y, in_w, g_input, w_c(C_SLOT_FG), text_line_h());
    } else {
        y = w_wrap(x, y, in_w, S(S0159), w_c(C_SLOT_MUTED), text_line_h());
    }

    y += 10;
    w_hr(x, y, in_w, w_c(C_SLOT_LINE));

    w_button(&CHAT_BTN_SEND, S(S0160),
             (chat_ready() ? W_BTN_PRIMARY : W_BTN_NORMAL) |
             (app_touch_on(&CHAT_BTN_SEND) ? W_BTN_PRESSED : 0));
    w_button(&CHAT_BTN_KBD, S(S0161),
             W_BTN_NORMAL | (app_touch_on(&CHAT_BTN_KBD) ? W_BTN_PRESSED : 0));

    /* 「思考强度」按钮（从设置屏搬来的那个旋钮，R_ROW_THINK 已删）。
     * 档位不是 0 时用主动色 —— "这一次会带思考内容"要在一屏里就看出来，
     * 不然用户得逐个点开才知道当前是哪一档。
     * 这家没有可调档位时整个不画（p->think == NONE），取舍见
     * CHAT_BTN_TLVL 上方的注释：值不锁，只是不画一个白点的键。 */
    if (provider_think_capable(p)) {
        char lbl[24];
        int  lvl = app_cfg()->ai.thinking;

        snprintf(lbl, sizeof lbl, S(S0900), thinking_name(lvl));
        w_button(&CHAT_BTN_TLVL, lbl,
                 (lvl != CONFIG_THINK_OFF ? W_BTN_PRIMARY : W_BTN_NORMAL) |
                 (app_touch_on(&CHAT_BTN_TLVL) ? W_BTN_PRESSED : 0));
    }

    /* 「思考」按钮：**没有思考内容时不画**。
     * 画一个点了没反应的键，比没有这个键更坏 —— 用户会以为程序坏了。
     * 箭头是 ▼/▶ 而不是 ▾/▸：后两个码位不在字库里，画出来是豆腐块
     * （旧版这里一直是个空心方框，还因此占着全宽），见 CHAT_BTN_THINK
     * 上方注释里的实测口径。 */
    if (any_think()) {
        char lbl[24];
        snprintf(lbl, sizeof lbl, S(S0162), g_think_open >= 0 ? " ▼" : " ▶");
        w_button(&CHAT_BTN_THINK, lbl,
                 (g_think_open >= 0 ? W_BTN_PRIMARY : W_BTN_NORMAL) |
                 (app_touch_on(&CHAT_BTN_THINK) ? W_BTN_PRESSED : 0));
    }

    /* 语音按钮：见 CHAT_BTN_MIC 的注释（为什么不在主按钮行里）。
     * 录着的时候把时长写在按钮上 —— "到底还在录吗"这种疑问，
     * 只有"已经 4 秒了"能回答，一句"正在录音"回答不了。
     * 十分位的精度在状态行（S0166，和音量条一起每帧刷）——
     * 按钮装不下"录 12.3s"（实测 69px > 可用 64），而按钮要回答的
     * 只是"还在录吗、多久了"，整秒够。
     *
     * ★ 2026-10-22：语音按钮**从聊天格移走**，只画在键盘格
     *   （用户要求"键盘页面才会出现语音开关，剩下页面都不出现"）。
     *   见 chat_voice_button_draw()。聊天格页眉右侧现在空着 ——
     *   思考强度/思考两个钮仍在标题右边，不会因此挤在一起。 */

    /* 上下文用量环：输入区右上角那块空位（x281..311 / y29..55）。
     * 刷新挂在渲染里做（内部按 150ms 节流，见 ctx_ring_refresh）——
     * 渲染是这个环唯一的心跳；把刷新放到别处，就意味着别处也得记着
     * 调它，而"忘了调"的表现是环停在旧值上—— 看不出来。 */
    if (ctx_ring_visible() && g_live_slot >= 0) {
        ctx_ring_refresh();
        ctx_ring_draw(ctx_ring_pct() / 100.0f);
    }

    /* 次要键单独一行。它们不能挤进底部栏 —— 那一行已经写满主操作
     * （发送/键盘/语音），再塞两个键必然超宽，而底部栏只有 26px 放不下第二行。
     * 这块空位本来就是留给它的。 */
    /* 有思考内容时补一句"[←/→] 思考" ——
     * 光有一行小字还不够，键位**写在屏上**才算告诉了人。
     * 没思考时这一句也不该出现（同按钮：不说做不到的事）。 */
    w_center((float)R_BOT_W / 2.0f, 202,
             any_think() ? S(S0168)
                         : S(S0169),
             w_c(C_SLOT_FAINT));

    chat_footer_hint();
}

/* ★ 摇杆 → 上屏滚动（2026-10-23 用户定的分工）。
 *
 *   「十字键控制下屏内容，摇杆上下控制上屏文字上下滑动」
 *
 *   为什么摇杆不用"每帧一格"：摇杆是连续量，按住不动时它每帧都给读数。
 *   按帧走格的话，稍微推一下就窜十几格，用户根本追不上看到哪。
 *   所以按"累积位移"走格：推得浅（|dy| 刚到死区外）几帧才一格，
 *   推到底则每帧一格，快慢由手决定 —— 这比加快捷键更符合直觉。
 *
 *   为什么要**清余数**：轻推一下、松手，余数若留着，下一次轻推就会
 *   多跳一格。表现是"滚动有时候会自己多跑一步"，只在慢推时出现，
 *   截图看不出来，只能靠这段注释记住。
 *
 *   为什么只在第 0 格（选项）之外生效：下屏面板（键盘/项目/文件/浏览）
 *   本身有上下选行的键位，摇杆若也抢着用，会变成"推摇杆改的是上屏、
 *   光标却在下屏乱动"。滚动只跟"看对话"有关，就该只在看对话时活着。
 *   —— 反过来说，用户在下屏翻文件时上屏滚走也是莫名其妙的行为。 */
static void chat_stick_scroll(void)
{
    /* ★ 2026-12-04：**取反**。libctru 的 circlePosition.dy 是「往上推为正」，
     *   而下面这套分支是按「dy 为负 = 上推」写的（沿用鼠标滚轮的直觉）。
     *   两边符号相反，真机表现就是"往下推、内容却往上跑"。
     *   在采集层改符号不行 —— app_circle_frame 是给所有屏共用的。 */
    int  dy    = -app_circle_y();
    bool moved = (dy > STICK_DEAD) || (dy < -STICK_DEAD);

    if (!moved) {
        /* 松手（或回中）：余数清零，见上面那段"为什么清余数" */
        g_stick_acc = 0;
        g_stick_was = false;
        return;
    }

    /* 推得越深走得越快：|dy| 从死区到满推（~156）线性映射到 min..max 两步长。
     * 死区边缘 STICK_STEP 走一格需要十几帧（慢慢挪），推到底 4 帧一格 */
    int mag  = (dy > 0 ? dy : -dy);
    int step = STICK_ACC + (mag - STICK_DEAD) / 8;
    if (step < STICK_ACC) step = STICK_ACC;

    g_stick_acc += step;
    g_stick_was  = true;

    if (g_stick_acc < STICK_STEP)
        return;
    g_stick_acc = 0;

    /* ★ 2026-12-04：一格 = **一行**（像素级），不再"换一条消息"。
     *   原来这里是 --g_scroll / ++g_scroll，一步跳过一整条消息
     *   （三五行的整块），读起来就像翻页 —— 用户的原话。
     *   现在只动 g_top_px：上推看更早（内容整体下移），下推看更新。
     *   边界交给 scroll_clamp（顶端 0、末尾贴底）。 */
    /* ★ 2026-12-27：思考阅读浮层开着时，摇杆滚的是浮层（阅读页），不是对话。 */
    if (g_think_open >= 0)
        think_view_scroll(dy < 0 ? -1 : +1);
    else
        /* dy < 0（上推）= 往回看更早的 → 内容下移 = g_top_px 变大 */
        scroll_by_lines(dy < 0 ? +1 : -1);
}

/* 等首字节期间的"还活着"心跳：把占位气泡写成「正在思考… Ns」。
 *
 * ★★ 2026-12-18：用户的原话是「确认之后回到主页面时，那个地方卡顿了好久」。
 *
 *   do_real_send 是**阻塞**的：首字节到之前 on_delta 一次都不会被调，
 *   也就是 live_flush 一次都不会跑，屏上只有那一帧走之前画的东西。
 *   真机日志对得上：从点「允许」到报错，中间 chat_enter 之后整整 4.6 秒
 *   一个帧都没走（400 失败 + 一次没必要的非流式重发，见 do_real_send）。
 *   屏上停的是什么？一个空的 AI 气泡 —— 占位文案被 do_real_send 清掉了。
 *
 *   这里借 tick（curl 进度回调，没数据也约每秒喊一次）把秒数走一格：
 *   数字在动，用户就不用猜"是它在想还是死了"。只在**一个字都还没到**时画
 *   （正文/思考一进来就交还给 on_delta 的节流刷新，不再由这里抢帧）。 */
static void live_wait_beat(void)
{
    static int wait_seq = -1;      /* 已经起算的那一轮（g_send_seq） */
    static u64 t0;
    static int shown = -1;         /* 屏上现在显示的秒数 */
    u64  now;
    int  secs;
    char tmp[64];

    if (g_live_slot < 0 || g_live_slot >= g_count)
        return;
    if (g_live_len > 0 || g_msgs[g_live_slot].think_len > 0)
        return;                     /* 已经有字进来了：不归它管 */
    if (!g_msgs[g_live_slot].text[0])
        return;                     /* 连占位文案都没有（不该发生）：不硬写 */

    now  = osGetTime();
    if (wait_seq != g_send_seq) {
        wait_seq = g_send_seq;
        t0       = now;
        shown    = -1;
    }
    secs = (int)((now - t0) / 1000);
    if (secs == shown)
        return;
    shown = secs;

    snprintf(tmp, sizeof tmp, "%s %ds", S(S0120), secs);
    snprintf(g_msgs[g_live_slot].text, CHAT_AITXT, "%s", tmp);
    text_changed(g_live_slot);
    reanchor();                     /* 行高万一变了，视口仍贴着最新 */
    live_flush();                   /* 两屏重画 + 提交 */
}

/* 请求进行中（"它在思考"）的下屏操作。
 *
 * ★★ 2026-12-18 用户原话：「它在思考的时候，我按十字键怎么没反应，
 *    无法操控下屏内容」。
 *
 *    原因很直接：整个请求期间主循环停在 do_real_send 里，chat_handle
 *    一次都不跑，能从外面进来的只有这个心跳。而它原先只读两样东西 ——
 *    B（叫停）和摇杆（上屏滚动）—— 十字键根本没被读过。
 *
 *    这里把主循环里"十字键管下屏"的那套**原样**接上（语义必须一致，
 *    否则同一个键在两种时候干两件事）：
 *      ←/→   切滑轨那五格（选项/键盘/项目/文件/浏览）
 *      ↑/↓   当前格的行光标；拼音键盘开着时归它翻候选
 *    改了就得重画 —— 主循环这时候不跑，没人替我们画。
 *
 *    在**选项格**（g_tab==0）还多接一下 A 与触摸：这一格里 A / 点一行
 *    全是本地动作（换档、复制代码、回到底部），没有一个会发请求，
 *    接进来没有风险；不接的话「回到底部」这颗新按钮在等待期间按了没反应，
 *    而人最想按它的时刻恰恰就是"等得发慌"的时候。
 *    面板格（键盘/项目/文件/浏览）的 A/Y 仍然是**不碰**的 ——
 *    那里按 A 可能等于"发送 / 安装 / 删任务"，请求还在飞时不能开这个口。
 *
 *    只认十字键 + 选项格的 A/触摸：B 的"叫停"在 chat_live_tick 里
 *    单独处理；X/Y/L/R 在请求期间各有各的语义（重发？切格？），不碰。 */
static void live_pad_keys(u32 down)
{
    static const u32 PAD = KEY_DLEFT | KEY_DRIGHT | KEY_DUP | KEY_DDOWN;
    bool changed = false;

    if (g_ctx_open)
        return;                     /* 用量弹窗是模态的，和主循环里一样吞键 */

    /* ★★ 2026-12-27：流式期间 L/R 也要能切滑轨。
     *
     *   用户报的 bug 是"L2 肩键移不了顶上的格"。主循环那条已经修了
     *   （见 chat_handle 里「滑轨的专属入口」），但**请求进行中走的是
     *   另一条路**：整个主循环被 do_real_send 阻塞，按键只经这里。
     *   这条函数原来压根不读 L/R —— 于是一边等回复一边想切到项目格看
     *   任务列表，按肩键毫无反应。而"等回复的几十秒"正是最想切格的时候。
     *
     *   ★ 放在这里（IME 分支之前），与 chat_handle 保持同一优先级：
     *     两处必须一致，否则"流式期间能切、流式结束反而不能切"这种
     *     反差比两边都不能切更难理解。 */
    if (down & (KEY_L | KEY_R)) {
        int prev = g_tab;

        g_tab = (down & KEY_L)
              ? (g_tab + CHAT_RAIL_N - 1) % CHAT_RAIL_N
              : (g_tab + 1) % CHAT_RAIL_N;
        chat_tab_after(prev);
        app_note("chat: rail(%s) -> %d (live)",
                 (down & KEY_L) ? "L" : "R", g_tab);
        live_flush();
        return;
    }

    /* ★ 2026-12-20：请求进行中也能点下屏「运行」（上屏代码框还看得见它） */
    if (chat_run_click()) {
        live_flush();
        return;
    }
    if (chat_code_click()) {
        live_flush();
        return;
    }

    /* 输入法开着：先归它（候选翻页/选择）。★ 2026-12-27：请求进行中也可能
     * 开着（十字键能切进「键盘」格），触摸/按键都得转交给它，否则下屏是死的。 */
    if (dockui_ime_active()) {
        int tx, ty;
        bool ch = false;

        if (app_touch_down(&tx, &ty)) {
            if (w_hit(&CHAT_MIC_IME, tx, ty))
                chat_mic_tap();
            else
                dockui_ime_touch(tx, ty);
            ch = true;
        } else if (down & PAD) {
            dockui_ime_keys(down);
            ch = true;
        }
        /* 请求还没结束：键盘上的「发送」登记取走丢掉，等这轮完了再正常发 */
        if (dockui_take_send())
            ch = true;
        if (!dockui_ime_active() && g_tab == 1) {
            g_tab = 0;              /* 键盘收起 → 回「选项」格 */
            ch = true;
        }
        if (ch)
            live_flush();
        return;                     /* 这里不重画：IME 那边自己有刷新 */
    }

    /* ★ 2026-12-27：思考阅读浮层开着 → ↑↓ 滚浮层、点页眉「思考」收浮层 */
    if (g_think_open >= 0) {
        int tx, ty;

        if (down & (KEY_DUP | KEY_DDOWN)) {
            think_view_scroll((down & KEY_DDOWN) ? +1 : -1);
            live_flush();
            return;
        }
        if (app_touch_down(&tx, &ty) && any_think() &&
            w_hit(&CHAT_BTN_THINK, tx, ty)) {
            think_toggle_latest();
            live_flush();
            return;
        }
    }

    /* 项目格挑模型那个模态（dockui_wants_lr）：←/→ 是"换一家的下一把"，
     * 不能抢去切格 —— 与主循环里那条规则同款（见 chat_handle 的说明）。 */
    if (g_tab > 0 && (down & (KEY_DLEFT | KEY_DRIGHT)) && dockui_wants_lr()) {
        dockui_keys(g_tab - 1, down);
        live_flush();
        return;
    }

    if (down & (KEY_DLEFT | KEY_DRIGHT | KEY_DUP | KEY_DDOWN)) {
        /* 十字键不左右切格（与主循环 chat_handle 一致），只交给当前格内部处理 */
        if (down & (KEY_DLEFT | KEY_DRIGHT))
            app_note("chat: dpad(L/R) local, tab=%d (live)", g_tab);
        if (g_tab == 0)
            dockui_keys_opt(down);
        else
            dockui_keys(g_tab - 1, down);
        changed = true;
    }

    if (g_tab == 0) {
        if (down & KEY_A) {
            dockui_keys_opt(down);
            changed = true;
        }
        {
            int tx, ty;
            if (app_touch_down(&tx, &ty)) {
                if (any_think() && w_hit(&CHAT_BTN_THINK, tx, ty)) {
                    think_toggle_latest();
                    changed = true;
                } else if (dockui_touch_opt(tx, ty)) {
                    changed = true;
                }
            }
        }
    }

    if (changed)
        live_flush();
}

/* ★★ 请求进行中的心跳（2026-12-04）。
 *
 *   用户的原话：「当我发送内容之后，通过摇杆就无法控制上文上下滑了，
 *   上面就卡住了，但是依然在处理任务。」
 *
 *   原因不是滚动坏了，是**根本没有代码在读摇杆**：一次聊天请求把主循环
 *   阻塞几十秒，hidKeysDown/hidKeysUp 一次都不跑。等首字节那几十秒里
 *   连 live_flush 都不会被调（它只在收到增量时跑），屏幕完全是死的。
 *
 *   传输层的心跳（HxReq.on_tick）是这条链上唯一
 *   "没数据也周期执行"的位置，所以读键 + 重画都放这儿。
 *   ★ 2026-12-18：驱动它的方式换成 httpx 的 20ms multi 轮询
 *     （原来挂 curl 进度回调，没数据时最慢一秒一次 —— 按键按一下
 *     只有 ~100ms，多半正好落在两次采样之间被漏掉）。
 *
 *   三条约束，都是踩过坑才写下来的：
 *     ① 只做轻活：它跑在传输的轮询里，做重活直接拖慢传输；
 *     ② 节奏不稳定（每秒几次到几十次），所以滚动量按**时间**折算，
 *        不能像主循环那样"一帧一行"，否则网速一变手感差好几倍；
 *     ③ 返回 false 才是叫停（传输会中止），true 表示继续收。
 */
static bool chat_live_tick(void *user)
{
    static u64 last_ms;
    u64 now;
    int dy, lines;
    u32 kd;

    (void)user;

    if (g_live_cancel)
        return false;

    hidScanInput();
    kd = hidKeysDown();

    /* ⚠️ 摇杆必须**在这里自己采一次**。
     *   app_circle_y() 只是 main.c 帧循环里 app_circle_frame() 留下的缓存，
     *   而那个循环此刻正被这次请求挡在门外面 —— 直接读它拿到的是
     *   "发出去那一刻"的旧值（基本是 0），摇杆永远动不了。
     *   这和 main.c 里那两行是同一套顺序，不是重复代码：
     *   一条在帧循环里跑，一条在请求中间跑，不会同时发生。 */
    {
        circlePosition cpos;
        hidCircleRead(&cpos);
        app_circle_frame((int)cpos.dx, (int)cpos.dy);
    }

    /* 等首字节那几十秒里没有增量，live_flush 不会被调 ——
     * 想中途放弃（B）就只能在这儿认。 */
    if (kd & KEY_B) {
        /* ★ 2026-12-27：思考阅读浮层开着 → B 先收浮层，不算取消请求。
         *   不收的话，用户看完思考想关掉、一按 B 把整轮生成掐了。 */
        if (g_think_open >= 0) {
            think_view_close();
            app_status_set(S(S0142));
            live_flush();
            return true;
        }
        g_live_cancel = true;
        app_note("live: cancel requested by tick");
        return false;
    }

    /* ★ 2026-12-18：十字键管下屏（切格 / 选行），和主循环里同一套分工。
     *   在此之前它在这段时间里完全没被读过 —— 用户的原话就是
     *   "思考的时候按十字键没反应，无法操控下屏内容"。 */
    live_pad_keys(kd);

    /* ★ 2026-12-18：没推摇杆也别直接走 —— 等首字节的这段时间里，
     * 秒表要动（见 live_wait_beat）。 */
    live_wait_beat();

    dy = -app_circle_y();
    if (dy <= STICK_DEAD && dy >= -STICK_DEAD) {
        last_ms = 0;                 /* 松手：下次重新起算 */
        return true;
    }

    now   = osGetTime();
    lines = last_ms ? (int)(now - last_ms) / 40 : 1;
    if (lines < 1)
        return true;                 /* 还不到一行的时间，攒着 */
    if (lines > 6)
        lines = 6;                   /* 卡了一下之后别一口气窜出去 */
    last_ms = now;

    if (g_think_open >= 0) {
        for (int k = 0; k < lines; ++k)
            think_view_scroll(dy < 0 ? -1 : +1);
    } else {
        scroll_by_lines(dy < 0 ? lines : -lines);
    }
    live_flush();
    return true;
}

static void chat_handle(u32 down, u32 held)
{
    (void)held;

    /* ★ 第一件事：收异步识别的结果。
     *   放在最前面，是因为"识别中"这一段屏幕看起来是静止的 —
     *   用户会去按 A/B，而结果晚一帧落地的话，那些按键会被当成
     *   "对着空输入框发送"。先在原地把结果并进输入框，再处理按键。 */
    asr_poll();

    /* ★ 2026-12-20：下屏页眉的「运行」按钮（上屏有 HTML 代码框且滚到可见时才有） */
    if (chat_run_click())
        return;
    if (chat_code_click())
        return;

    /* ★ AI 在等回答：这一屏只认提问页，别的键一律不理。
     * 不接管的话，用户按 A 会"切到某一格"、按 B 会直接退屏 ——
     * 而屏幕上明明摆着几个选项，看起来像"点了没反应"。 */
    if (g_ask_q[0] || g_ask_opts[0]) {
        const int n = ask_opt_count();

        if (n > 0) {
            if (down & KEY_DUP)   { g_ask_sel = (g_ask_sel + n - 1) % n; return; }
            if (down & KEY_DDOWN) { g_ask_sel = (g_ask_sel + 1) % n; return; }
        }
        if (down & KEY_A) {
            /* 没有选项时 A = "去键盘回答"。
             * 这里绝不能落到 ask_choose()：那里拿不到第 0 项会直接 return，
             * 于是按键被吃掉、屏幕上什么都没发生。 */
            if (n > 0)
                ask_choose(g_ask_sel);
            else
                ask_to_keyboard();
            return;
        }
        if (down & KEY_Y) { ask_to_keyboard(); return; }
        if (down & KEY_B) {
            g_ask_opts[0] = '\0';
            g_ask_q[0]    = '\0';
            app_status_set("先不选");
            return;
        }
        {
            int tx, ty;
            if (app_touch_down(&tx, &ty)) {
                for (int i = 0; i < n; ++i) {
                    Rect r = ask_btn_rect(i);

                    if (w_hit(&r, tx, ty)) { ask_choose(i); return; }
                }
                /* 没有选项时那颗「键盘输入」按钮占的是第 0 个位置 */
                if (n == 0) {
                    Rect r = ask_btn_rect(0);

                    if (w_hit(&r, tx, ty)) { ask_to_keyboard(); return; }
                }
            }
        }
        return;
    }

    /* ★ 消息操作菜单开着：整屏归它，只认上下/A/B 和点按钮。
     *   必须在下面那条"B 一律退屏"之前拦下 —— 否则按 B 会直接离开对话屏，
     *   而用户以为只是关掉菜单。 */
    if (g_more_open) {
        int tx, ty;

        if (down & KEY_DUP)   { g_more_sel = (g_more_sel + MORE_N - 1) % MORE_N; g_more_arm = 0; return; }
        if (down & KEY_DDOWN) { g_more_sel = (g_more_sel + 1) % MORE_N;          g_more_arm = 0; return; }
        if (down & KEY_A)    { more_run(g_more_sel); return; }
        if (down & KEY_B)    { g_more_open = false; g_more_arm = 0; return; }

        if (app_touch_down(&tx, &ty)) {
            for (int i = 0; i < MORE_N; ++i) {
                Rect r = { (float)W_BOT_MARGIN, 56.0f + (float)i * 38.0f,
                           (float)W_BOT_USABLE, 34.0f, 0 };

                if (w_hit(&r, tx, ty)) {
                    if (i != g_more_sel)
                        g_more_arm = 0;
                    g_more_sel = i;
                    more_run(i);
                    return;
                }
            }
        }
        return;
    }

    /* ★ 2026-12-28：上下文用量弹窗（模态）提到最前 —— 原来排在面板分支
     *   之后，选项格/面板格都先 return，弹窗开着时按键触摸全落到别处。 */
    if (g_ctx_open) {
        int mx, my;

        if (app_touch_down(&mx, &my)) {
            if (w_hit(&CTX_POP_BTN, mx, my)) {
                g_ctx_open = false;
                return;
            }
            if (w_hit(&CTX_CMP_BTN, mx, my)) {
                int n = ctx_compress();

                app_status_set(S(S1028), n);
                return;             /* 留在弹窗：能立刻看到百分比降下来 */
            }
            return;                 /* 弹窗是模态的，点到别处也吞掉 */
        }
        if (down & KEY_B) {
            g_ctx_open = false;
            return;
        }
        return;                     /* 其余全吞 */
    }

    /* ★★ 2026-10-23 真机反馈：「只要选进去，就按 B 退不回主页面」。
     *
     *   查下来 B 在这条链上有三个吃法，用户得按 2~3 次才出得去：
     *     ① 键盘展开  → 清空输入串（看起来只是光标没了）
     *     ② 键盘/面板展开 → g_tab 归零，"收起面板"而不是退屏
     *     ③ 都没有时才 app_pop()
     *   每一次都有视觉变化，但**变化都不像"退出"**，于是主观感受就是
     *   "按 B 没反应"。
     *
     *   现在改成一条路：**B 就是"离开这一屏"**。
     *   唯一的例外是"输入框里有字母" —— 那时先清输入，因为用户
     *   敲错拼音时最想按的就是 B，直接退屏会把整句话丢掉。
     *   清完再按一次就退，最多两次，而且第二次一定退。
     *
     *   放在函数最前面：不能有任何一个分支抢在它之前（以前就抢了）。 */
    if (down & KEY_B) {
        /* ★ 2026-12-27：思考阅读浮层开着 → B 先收浮层（不退出这一屏） */
        if (g_think_open >= 0) {
            think_view_close();
            app_status_set(S(S0142));
            return;
        }
        /* ★★ 2026-12-27 用户报的 bug：「我按进入输入法，我按 B 键退出，
         *   就直接退到主页面了，那这很影响操作。」
         *
         *   根因是这一支把**两件事合并成了一个动作**：收起键盘之后
         *   没有 return，继续往下落到 `app_pop()` —— 于是"收键盘"
         *   和"离开对话屏"是同一件事。用户按 B 想收键盘，屏幕却直接
         *   跳回主界面，而且**已经聊的内容看着像被丢了**（其实没丢，
         *   但那个视觉冲击就是"我退出了"）。
         *
         *   B 的语义应当是**一层一层退**，每按一次退一层：
         *     思考浮层 → 输入法/键盘格 → 本屏
         *   这是掌机上所有系统的共同预期（关闭最上面的东西）。
         *
         *   保留原来的"有字先清"：敲错拼音时最想按 B，直接退屏会丢掉
         *   整句话。清完再按一次才收键盘，最多三次就能退出这一屏。
         *   代价是"想退屏得按三下"，但那三下每一次都有看得见的变化，
         *   而原来那一下的变化是"跳回主界面" —— 那不是变化，是事故。 */
        if (dockui_ime_active()) {
            if (ime_input()[0]) {
                ime_reset();            /* 敲错了：先清，不退 */
                return;
            }
            dockui_ime_close();         /* 键盘空着：只收起键盘，留在本屏 */
            /* 键盘格（g_tab==1）的展开状态就是"输入法开着"本身，
             * 收起键盘后这一格已经空了 —— 顺带退回「选项」格，
             * 与 live_pad_keys 里那条 `!dockui_ime_active() && g_tab==1`
             * 保持一致（否则下屏会停在一张空白的键盘页上）。 */
            if (g_tab == 1) {
                int prev = g_tab;

                g_tab = 0;
                chat_tab_after(prev);
            }
            app_status_set(S(S1059));
            app_note("chat: B -> ime closed (stay on screen)");
            return;
        }
        /* 录音中离开要收尾，否则采样会一路涨到 5 秒上限 */
        if (g_rec || g_asr_armed) {
            g_rec       = false;
            g_asr_armed = false;
            voice_stop();
            app_note("voice: cancelled by leaving screen");
        }
        app_pop();
        return;
    }

    /* ★★ X 必须在**滑轨/面板之前**拦：面板格的分发是
     *   `dockui_keys(...); return;`，任何放在它后面的键都到不了 ——
     *   2026-12-04 第一版就把它放在后面，结果只有"选项"格按得动 X，
     *   在键盘格按 X 什么也不发生，紧接着的 A 反而被面板当成"发送"。
     *   它做的是"对着整段对话"的事，跟当前在哪个格无关，所以提到这里。 */
    if (down & KEY_X) {
        /* 项目格的页脚写的就是「X 换模型」：在「项目」格把 X 还给项目面板
         * （切下一个可用 API，含已登录豆包），不再弹整段对话的消息菜单。 */
        if (g_tab == 2 && !dockui_ime_active() && !g_more_open && !g_ctx_open) {
            dockui_keys(g_tab - 1, down);
            return;
        }
        /* ★★ 2026-12-06：上一条发送**失败了**，X 就直接重发，不弹菜单。
         *
         *   用户的原话：「还要给用户一个重新发送的机会。比如他编辑了
         *   一长段话，你可以按一个按键重新发送；如果发送失败、报错。」
         *   3DS 上重打一段话的代价远高于电脑 —— 失败一次丢掉整段，
         *   是这个软件最劝退的瞬间之一。
         *
         *   为什么不新增一个键：面键/肩键/十字键已经全满了（A 发送、
         *   B 退屏、Y 拼音、X 菜单、L/R 滑轨、SELECT 短语、ZL 语音、
         *   ZR 全局截图）。而 X 本来就是"更多"——它的第一项正是「重发」，
         *   在失败态把这一步直接省掉，语义不冲突：**能重发的时候，
         *   用户想要的就是重发**。
         *
         *   ★ 重发走的是 resend()：它会把失败的那条我说话和它下面的错误
         *     气泡一起截掉再重发，所以历史里不会留下"两条一样的问句"，
         *     也不会留下一条已经作废的错误记录。 */
        /* ⚠️ 三个前置条件，缺一个都会误重发 —— 重发要花钱，还会覆盖输入：
         *   · `!g_input[0]`：输入框里有字说明他已经在打**新**的话了，
         *     这时候重发会把那段字冲掉（resend 会改写 g_input）。
         *   · `!dockui_ime_active()`：拼音键盘开着同理，而且它的缓冲
         *     和 g_input 是同一块。
         *   · `!g_ctx_open`：上下文用量弹窗是模态的，但它的按键处理
         *     （见本函数末尾）排在**这里之后**，不加这一条就会被绕过。
         *   三个都不满足时才落回"开菜单"那条老路。 */
        if (last_send_failed() && !g_input[0] && !dockui_ime_active()
            && !g_ctx_open) {
            app_note("chat: X -> resend (last send failed)");
            resend(false);
            return;
        }

        /* ★ 为什么是 X 而不是 START（2026-12-04 实测踩到）：
         *   main.c 把 **START 当全局退出键**（`if (down & KEY_START) break;`），
         *   在对话屏按它不会"没反应"，而是**直接退出整个程序**。
         *   脚本趟里按 START 之后所有步骤都被吞掉，正是这个原因。
         *   X 原来的活（去配 Key）只是低频的一次性动作，挪进菜单即可。 */
        g_more_open = true;
        g_more_sel  = 0;
        g_more_arm  = 0;
        app_note("chat: more menu open");
        return;
    }
    /* 滑轨已挪到**上屏蓝带子**（2026-12-27 用户要求）：
     * 上屏没有触摸屏，滑轨只由 L/R 肩键切换（见下方 L/R 专属入口）。
     * 原来下屏 y=24..42 的滑轨触摸热区必须删掉 —— 不删的话，手指点下屏
     * 顶部页眉/内容框（y<42）会被误算成"点滑轨切格"。 */

    /* ★★ 2026-10-23 真机反馈：「对话的那个 ZL 没反应」。
     *
     *   查下来 ZL 的处理原本排在**整条链的末尾**（触摸 → 键盘 → 弹窗 →
     *   短语 → 导出…之后），而中间任何一个 return 都会把它吃掉。
     *   最容易踩的就是**键盘展开**那一段：`dockui_ime_active()` 为真时
     *   整帧归 IME，ZL 根本走不到。
     *
     *   现在提到 B 的旁边 —— 语音是"按住说话"，它不该依赖任何别的状态。
     *   只认**边沿**：按住期间反复进 voice_begin 会把录到一半的缓冲 reset 掉。
     *   `held` 也要算进去：ZL 按住不放时 down 只有第一帧有。 */
    if ((down | held) & KEY_ZL) {
        bool zl_now  = true;
        bool zl_edge = !g_zl_prev;

        g_zl_prev = zl_now;
        /* ZL 边沿本身也要留痕：如果 voice.log 里连 "zl down" 都没有，
         * 那就不是识别的问题，是这个键根本没被读到（或用户按的是别处）。
         * 这一行把"没反应"和"识别失败"彻底分开 —— 两者在屏上长得一样。 */
        if (zl_edge)
            vlog("zl down");
        if (zl_edge && asr_pending()) {
            /* 上一句还在识别：不重开录音。重开会覆盖 g_asr_pcm 指向的
             * 录音缓冲，而线程正在读它 —— 识别出来的会是两句话的混合。 */
            /* 不能只把状态行留在"正在识别…"上 —— 用户按了没动静，
             * 而屏上那句话从上一句说完就在那儿，看起来像"按键根本没反应"。
             * 必须明确说"是上一句还没回来"。 */
            app_status_set(S(S1013));
            vlog("zl ignored: asr busy");
            return;
        }
        if (zl_edge)
            voice_begin();          /* 返回 void；成功/失败它自己设状态行 */
        /* ★★ 按住期间**必须自己搬采样**（2026-10-24 修）。
         *
         *   这一句 return 挡住了函数末尾那段 voice_pump()，于是按住 ZL
         *   期间一个采样都没搬进来：松手时 voice_ms()=0、bytes=0，
         *   被判成"太短，请再说一遍"，而用户明明按了整整一秒多。
         *   症状极具误导性 —— 屏上只有"太短"两个字，看起来像麦克风没收到声音；
         *   而 micprobe（自己单开一轮采集）一切正常，于是很容易得出
         *   "模拟器麦克风不行"的错误结论。两条路互不替证，正是这个道理。
         *
         *   这个 bug 是 2026-10-23「把 ZL 提到最前面」时带出来的：
         *   原来只在**边沿那一帧** return，按住期间会落到函数末尾的
         *   pump 那里；改成"按住期间每帧都 return"之后，pump 就永远轮不到。
         *   教训：为了让某个键"不被别人抢"而提前 return，就得把它
         *   自己那份每帧工作一并搬进来 —— 否则挡掉的不只是别的键。 */
        if (g_rec) {
            voice_pump();
            /* 每 250ms 把"录了几秒 / 有没有声音"写到状态行。
             * 语音一直是"按了没反应"的重灾区 —— 至少要让用户当场看出
             * 麦克风到底有没有在工作，而不是松手之后才发现是空的。 */
            voice_live_status();
            if (voice_full())
                voice_finish();
        }
        return;                     /* 按住期间每帧都停在这里，别往下走 */
    } else if (g_zl_prev) {
        g_zl_prev = false;
        vlog("zl up");
        voice_finish();             /* 松手：收尾并发识别 */
        return;
    }

    /* ★ 语音收尾的下一帧：这里必须**先于面板分支**。
     *   g_asr_armed 是在 voice_finish 里置的，而 voice_finish 只在
     *   "松手那一帧"跑一次；下一帧如果先撞上下面的
     *   `if (g_tab > 0) { dockui_keys(...); return; }`，识别就永远发不出去。
     *   键盘格（g_tab==1）正是按 ZL 说话最常用的地方，所以这条
     *   放到这里不是"更整齐"，是"否则功能不成立"。 */
    if (g_asr_armed) {
        g_asr_armed = false;
        do_asr();
        return;
    }

    /* ★ 摇杆 = 上屏滚动（见 chat_stick_scroll 上方那段）。
     *   放在这里（ZL 之后、各面板之前）的理由：
     *     ① ZL 是语音，按住期间每帧都 return —— 摇杆不该抢它的帧；
     *     ② 面板格（键盘/项目/文件/浏览）有自己的十字键选行，摇杆在那里
     *        滚上屏，用户会觉得"推摇杆把别的东西也带跑了"。
     *
     * ★ 2026-12-04 用户定的分工：**摇杆只管上屏对话，下屏一律交给十字键**。
     *   所以这里**不再有任何条件** —— 全程序只有 chat_stick_scroll 这一个
     *   消费者读摇杆（全仓 grep app_circle_* 只有这一处，下屏面板从头到尾
     *   没读过它）。放开条件是为了排除"某格不响应"这类误判：
     *   无论当前在哪一格、键盘是否展开，推摇杆都且只滚上屏。
     *   下屏的选行/翻页全部来自 KEY_DUP / KEY_DDOWN，与摇杆无关。 */
    chat_stick_scroll();

    /* ★★ 上一帧按了发送：占位消息已经画出来了，现在才真的发请求。
     *
     *   ★ 2026-10-24：这一段**从"输入框视图"尾部搬到这里**（第 0 格与
     *   面板格的分支之前）。原先它在函数很靠后的位置，而那两个分支都以
     *   `return` 结尾 —— 于是从键盘格发出的消息，g_pending 永远等不到
     *   处理：占位气泡画在屏上、请求一个字节都没出去，而且**没有任何报错**。
     *   现象是"按了发送，屏上多了一条'正在想…'，然后就一直想下去"。
     *
     *   这个 bug 只在"发送入口不在第 0 格"之后才可能出现 —— 所以它不是
     *   老代码的错，是搬动键位时带出来的。教训：凡是 `if (x) { ...; return; }`
     *   的分支，后面挂的收尾逻辑都要重新问一遍"还有没有别的路能到这里"。
     */
    if (g_pending) {
        g_pending = false;

        /* ★★ 先把这一帧画出来，再进阻塞请求（2026-12-04）。
         *
         *   do_real_send 是**阻塞**的：流式期间靠 on_delta→live_flush 每几十
         *   毫秒重画一帧，但**首字节到之前**一次都不会画。而这一轮可能是
         *   "刚点了允许、屏幕刚从确认屏退回来"—— 用户看到的是确认屏那一帧
         *   定格不动。真机上最坏的一次实测是：等 36 秒一个字节都没回来
         *   （curl -52 GOT_NOTHING），加上退回非流式的第二趟，屏幕整整
         *   几分钟纹丝不动 —— 用户只能得出"卡死了"这个结论。
         *
         *   这一句把"正在想…"+ 刚压进列表的占位气泡先落到屏上，
         *   于是同样一段等待，看起来是"它在想"，不是"它死了"。
         *   代价是一个多余的 r_end/swap，几十微秒。 */
        app_render();

        do_real_send();
        /* 回复已经画出来了。这条回复里如果带着动作，现在才推确认屏 ——
         * 放在这里的理由：do_real_send 是阻塞的，在里面 push 会把刚画好的
         * 回复盖过去，用户还没看清 AI 说了什么就被要求做决定。 */
        if (g_action_ready) {
            g_action_ready = false;
            actions_set_level(app_cfg()->security.current_level);
            /* ★★ 2026-12-20 用户要求：「我现在已经开 L5 级了，为什么还会有
             *   任务来确认？L5 级应该是完全不需要确认的呀」——
             *   L5 下直接执行（confirm_auto_run 走的是同一个 do_run：白名单、
             *   参数校验、审计、结果回灌一件不少，只是不停下来等按键）；
             *   其余等级照旧推确认屏。未知/白名单外的动作 confirm_auto_run
             *   返回 false，仍会推确认屏让用户看见。 */
            if (app_cfg()->security.current_level >= 5 &&
                confirm_auto_run()) {
                push_act_event();   /* 已执行的结果照样进对话流 */
                auto_continue();    /* 直接续跑下一轮（不等 pop 回屏） */
            } else {
                app_push(SCREEN_CONFIRM);
            }
        }
        return;
    }

    /* ★★ 2026-10-27：在「键盘」格里，IME 的上屏目标必须是**对话输入框**。
     *
     *   键盘格的「拼音」按钮只是把 g_ime 置真、**不重新绑定** ——
     *   所以绑定取决于最后一次 ime_bind。而本屏在 IME 关闭时会 bind(NULL,0)，
     *   于是：点「拼音」→ 打出来的字进了**工作台的 g_text**，
     *   对话输入框仍然是空的（按发送会说 Empty input）。
     *   实测就是这么翻车的：脚本填好了句子，发出去却是空输入。
     *
     *   修法：只要停在键盘格，每帧把绑定指回 g_input。每帧一次是想让
     *   "从别的屏切回来"也自动纠正，不必在每条路径上都记得补一句。 */
    if (g_tab == 1)
        dockui_ime_bind(g_input, CHAT_TEXT);

    /* 新建任务起名（自绘编辑）：SELECT 或点「收起」= 确认建项并进选 API 页，B = 取消。
     * 放在 L/R 切格与全局 X 菜单之前，避免起名途中被切格/菜单抢走键盘。 */
    if (dockui_task_naming_active()) {
        int tx, ty;
        if (down & KEY_SELECT) {
            dockui_task_naming_finish(true);
        } else if (down & KEY_B) {
            dockui_task_naming_finish(false);
        } else if (app_touch_down(&tx, &ty)) {
            dockui_ime_touch(tx, ty);
            if (!dockui_edit_active())
                dockui_task_naming_finish(true);
        } else if (down) {
            dockui_ime_keys(down);
        }
        return;
    }

    /* ★★ 2026-12-27 用户报的 bug：「我说 L2 两个按键可以在顶上移动顶上那个
     *   选项键盘项目文件，然后结果移不了。」
     *
     *   根因：L/R 的处理写在函数**很靠后**的位置（原来在 KEY_SELECT 之后），
     *   而这条屏上有两道"先 return"的闸挡在它前面：
     *     ① `if (g_tab > 0) { ...; return; }` 面板分支；
     *     ② `if (dockui_ime_active()) { ...; return; }` 输入法分支。
     *   于是"L2 肩键切格"只在第 0 格、且键盘没展开时有效 ——
     *   进了键盘格（IME 一定开着）就再也不动，正是用户报的现象。
     *
     *   这是 2026-12-04 X 键那个坑的**第三次复现**（同一个形状：
     *   `if (...) { ...; return; }` 把后面所有键吃掉）。所以这次不搬顺序，
     *   而是把 L/R 提到这两道闸**之前** —— 滑轨是这一屏的"底盘"，
     *   任何格子、任何状态都该能切走。
     *
     *   ★ 为什么敢抢在 IME 之前：面板里 L/R 只在**输入法候选页**绑着
     *     "翻页"（sc_dock.c 的 dockui_ime_keys），而候选翻页真正的键是
     *     ↑↓ / ←→（用户习惯），L/R 只是额外的便利。用明确要的
     *     "肩键切格"换掉一个便利绑定是划算的 —— 何况切格之后
     *     ↑↓ 照样能翻候选。
     *
     *   唯一的让位项：项目格的"挑模型"模态（dockui_wants_lr）里
     *   ←/→ 是"换一家的下一把"。那里让的是**十字键**，不是 L/R。 */
    if (down & (KEY_L | KEY_R)) {
        int prev = g_tab;

        g_tab = (down & KEY_L)
              ? (g_tab + CHAT_RAIL_N - 1) % CHAT_RAIL_N
              : (g_tab + 1) % CHAT_RAIL_N;
        chat_tab_after(prev);
        app_note("chat: rail(%s) -> %d", (down & KEY_L) ? "L" : "R", g_tab);
        return;
    }

    /* 拼音键盘展开时，一切按键归它 */
    if (dockui_ime_active()) {
        int tx, ty;
        if (app_touch_down(&tx, &ty)) {
            if (w_hit(&CHAT_MIC_IME, tx, ty)) {
                chat_mic_tap();
                return;
            }
            dockui_ime_touch(tx, ty);
            /* ★ 2026-12-27：记一笔"这次触摸之后输入框里有多少字节"。
             * 没有这条时，"点了 8 次只进去 3 个字"和"点都点不动"在
             * status 里长得一模一样 —— 前者是灵敏度问题，后者是链路断了。
             * 它也让 IME 触摸第一次可以被自动化验收量化（数 note 条数
             * 对比实际字节数）。 */
            app_note("ime: touch %d,%d -> in=%d pin=%d",
                     tx, ty, (int)strlen(g_input), (int)strlen(ime_input()));
        } else {
            dockui_ime_keys(down);
        }

        /* ★ 2026-12-26：底栏「输入法」切到系统输入法 → 收起自绘键盘，弹系统 swkbd。
         *   系统键盘自己接管下屏（模拟器里是 Qt 窗口），我们的内容框管不了它，
         *   所以这里只能让位；返回值仍写进 g_input（open_keyboard 自己处理）。 */
        if (dockui_ime_take_sysreq()) {
            /* ★ 2026-12-27：从系统键盘返回必须回到**原来的输入页面**
             * （留在「键盘」格并重新展开输入法），不能退回「选项」格。
             * 原来的写法 `if (g_tab == 1) g_tab = 0;` 就是退回选项格的元凶。 */
            int prev_tab = g_tab;
            int prev_mode = dockui_ime_mode_now();
            dockui_ime_close();
            dockui_ime_bind(NULL, 0);
            open_keyboard();
            if (prev_tab == 1) {
                g_tab = 1;
                dockui_ime_bind(g_input, CHAT_TEXT);
                dockui_ime_open_mode(prev_mode);  /* 只清拼音串，不动刚写回的 g_input */
                dockui_ime_allow_send(true);
            }
            app_note("chat: syskbd back -> tab=%d ime=%d in=%d",
                     g_tab, (int)dockui_ime_active(), (int)strlen(g_input));
            return;
        }

        /* ★★ 2026-11-18 用户反馈：「打完了发不上去，我只有退到主页面后才能发送」。
         *   键盘里按 Y（或点动作行最后一格「发送」）现在直接发，
         *   不必再"收起键盘 → 回聊天格 → 找发送键"绕一圈。
         *
         *   发送登记仍然走 dockui_take_send() —— 和键盘格那个「送到对话」
         *   是同一个开关，"发送只有一条路"这条约束没有破。
         *   发之前先收起键盘：发出去的那条气泡在上屏，键盘盖着下屏，
         *   收起来才能立刻看到"确实发出去了"（这正是用户说的"看不到"）。 */
        if (dockui_take_send()) {
            dockui_ime_close();
            dockui_ime_bind(NULL, 0);
            if (g_tab == 1) g_tab = 0;  /* 键盘收起 → 回「选项」格 */
            do_send();
            return;
        }

        /* ★ 这一帧把它关掉了 → 立刻解绑。
         *   不解绑的话，若本屏随后被 leave（用户按 B 一路退出去），
         *   g_ime_dst 仍指着这个屏的静态 g_input。虽然它也是静态的、
         *   地址不会失效，但一旦别处也用 ime 就会写错地方。
         *   绑定只该在"用它的这一屏"期间存在。 */
        if (!dockui_ime_active()) {
            dockui_ime_bind(NULL, 0);
            if (g_tab == 1) g_tab = 0;  /* 键盘收起 → 回「选项」格（旧键盘页已删） */
            /* 上屏内容变了，让本帧重绘输入框。app_status_set 已经
             * 提示过，这里只补一条落盘记录便于真机排查。 */
            app_note("chat: ime closed, input=%d bytes",
                     (int)strlen(g_input));
        }
        return;
    }

    /* ★ 第 0 格（选项）：点某一行 = 切一格。
     *   放在滑轨判定**之后** —— 滑轨压在选项行上方，点滑轨要优先切格。 */
    if (g_tab == 0) {
        int tx, ty;
        if (app_touch_down(&tx, &ty)) {
            /* ★ 2026-12-27：页眉右侧「思考」钮（整屏唯一展开完整思考的入口） */
            if (any_think() && w_hit(&CHAT_BTN_THINK, tx, ty)) {
                think_toggle_latest();
                return;
            }
            /* ★ 2026-12-28：页眉右侧用量环（环 + 百分比整块可点） */
            if (ctx_ring_visible() && g_live_slot >= 0 && !g_rec && !g_asr_armed &&
                w_hit(&CTX_RING_HIT, tx, ty)) {
                g_ctx_open = true;
                return;
            }
            dockui_touch_opt(tx, ty);
            return;
        }
        /* 十字键四向都归选项面板（上下选行、左右改当前行的值），不再切滑轨。 */
        if (down & (KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT)) {
            if (down & (KEY_DLEFT | KEY_DRIGHT))
                app_note("chat: dpad(L/R) local, tab=%d", g_tab);
            dockui_keys_opt(down);
            return;
        }
        if (down & KEY_A) {
            dockui_keys_opt(down);
            return;
        }
    }

    /* 面板格：交给组件；B 回聊天格 */
    if (g_tab > 0) {
        int tx, ty;
        if (app_touch_down(&tx, &ty)) {
            /* ★ 语音开关只在键盘格（g_tab==1）。
             *   先判它，再交给面板 —— 它是**画在页眉上**的，而页眉
             *   不属于面板内容区，dockui_touch 不会认它。 */
            if (g_tab == 1 && w_hit(&CHAT_BTN_MIC, tx, ty)) {
                chat_mic_tap();
                return;
            }
            dockui_touch(g_tab - 1, tx, ty);
            /* 触摸「送到对话」同样只登记、由本屏发（见按键那段的说明）。
             * ⚠️ 这一句不能省：点了按钮却要再按一下 Y 才发，
             *   用户会认定"这个按钮是坏的"。 */
            if (dockui_take_send())
                do_send();
            return;
        }
        /* ★ B 不再在这里处理 —— 它已经在 chat_handle 开头统一退屏。
         *   原先这里 `g_tab = 0; return;` 只收起面板不退屏，
         *   是"按 B 出不去"的第二个原因。 */
        /* 十字键四向（含 ←/→）全部交给当前面板内部处理，不用于切滑轨；
         * 切滑轨只走肩键 L/R。 */
        /* ★ SELECT 在**任何格子**都换短语（见 chat_fill_phrase 的注释）。
         *   必须问一句面板要不要它：项目格的 SELECT 是"删掉这个任务"，
         *   抢过来就会变成"想删任务却把输入框填满了"，而且删不掉。 */
        if ((down & KEY_SELECT) && !dockui_wants_select()) {
            chat_fill_phrase();
            return;
        }
        {
            if (down & (KEY_DLEFT | KEY_DRIGHT))
                app_note("chat: dpad(L/R) local, tab=%d", g_tab);
            dockui_keys(g_tab - 1, down);
            /* ★ 面板可能登记了"发送"（键盘格按 Y / 点「送到对话」）。
             *   必须在这一帧就取走并发出去：面板自己不知道怎么发 ——
             *   它没有 g_pending、不会画占位、也不认识 chat_ready()。
             *   放在这里而不是面板里回调，是为了让"发送只有一条路"
             *   （do_send），否则"两条发送路径行为不一致"迟早会出问题。 */
            if (dockui_take_send())
                do_send();
            return;
        }
        /* 落到下面那条统一的 ←/→ 切格处理 */
    }

    /* ★ 2026-12-04：这段**已经从面板分支后面搬到前面**（见 ZL 处理之后）。
     *   原来它写在这里，注释还写着"必须在最前面"——但它前面就是
     *   `if (g_tab > 0) { dockui_keys(...); return; }`。
     *   于是用户在**键盘格**按住 ZL 说完，g_asr_armed 被置 1 之后，
     *   主循环每一帧都在面板分支就 return 了，永远走不到 do_asr：
     *   屏上状态行停在"正在识别…"，识别一次都没发出去，看着就是卡死。
     *   真机日志里的证据是「stop ok」后面**没有 asr begin**。 */

    if (g_rec) {
        /* 每帧把新增的采样搬进来。这一步**不能跨帧攒** ——
         * 攒着不采，用户会看到"录了 2 秒只出来 0.5 秒"，而这在内层
         * 完全看不出来（voice_pump 老老实实返回 0）。 */
        voice_pump();
        /* 触摸开录（麦克风按钮）走的是这条路，不是 ZL 那条 ——
         * 状态行同样要实时涨，否则又变成"按了没反应"。 */
        voice_live_status();
        /* 只认「录满 5 秒硬上限」兜底；正常停录由 ZL 释放边沿触发
         * （见下方 zl_edge 分支）。不再用静音检测（voice_silent_long）提前切，
         * 否则说话中途一停顿就被误停、要重录。 */
        if (voice_full())
            voice_finish();
    }

    /* ── 环弹窗的模态吞键 ────────────────────────────────────────
     * 开着的时候，除了「返回」钮和 B，这个屏谁都不认。
     *
     * 为什么必须吞：用户开着弹窗按 SELECT，短语被换掉了，而弹窗
     * 整块盖着输入框 —— 一个"我明明没动它却变了"的状态。
     * 这种事的排查成本比写这十几行高得多。
     *
     * 为什么放在 g_pending 之后：上一帧按了发送的话，这一帧必须
     * 让请求发出去。吞在它前面会开出"点了发送、又点了环，请求就
     * 永远不发"的窗口（弹窗不会自己关）。
     *
     * 录音的两条路（ZL 边沿、MIC 触摸）不走弹窗：它们会被吞掉，
     * 于是"停录"的那一下没了，录音一路涨到 5 秒硬上限，而弹窗
     * 盖着屏、用户看不见按钮上那个计时。所以环在录着的时候
     * **不接客**（下方触摸分支的条件）—— 从源头去掉这个组合，
     * 比在模态里给语音开特例简单。 */
    /* 触摸：模拟器里鼠标点底屏 = 触摸，真机手指同理。
     * 触摸只有按下沿那一帧，先查它，再看按键。 */
    int tx, ty;
    if (app_touch_down(&tx, &ty)) {
        /* 环：点它开用量弹窗。录着的时候不接客（见上方模态注释：
         * 弹窗会吞掉停录的那一下，而录音被盖着看不见）。 */
        if (ctx_ring_visible() && g_live_slot >= 0 && !g_rec && !g_asr_armed &&
            w_hit(&CTX_RING_HIT, tx, ty)) {
            g_ctx_open = true;
            return;
        }
        /* 思考强度：这家有可调档位时才画这个钮（render_bottom 同一
         * 条件），命中判断必须和画它的条件一致，否则会出现"看得到
         * 点不着"或"点着了却没画"—— 后者更糟：改了个看不见的档位。 */
        if (provider_think_capable(chat_provider()) &&
            w_hit(&CHAT_BTN_TLVL, tx, ty)) {
            cycle_think_level(+1);
            return;
        }
        if (w_hit(&CHAT_BTN_SEND, tx, ty)) { do_send(); return; }
        /* ★ 键盘按钮 → 我们自己的拼音 IME，不再开系统 swkbd。
         *   3DS 的系统键盘**没有中文拼音页**（SWKBD_TYPE_WESTERN 在日版
         *   机器上还会关掉假名输入），中文根本打不出来 —— 这就是用户
         *   反馈的"中文输入法有问题"。上屏目标绑到本屏的 g_input，
         *   cap 传 CHAT_TEXT（字节），写不下由 ime_commit_idx 整字拒绝。 */
        if (w_hit(&CHAT_BTN_KBD,  tx, ty)) {
            dockui_ime_bind(g_input, CHAT_TEXT);
            dockui_ime_open();
            /* 对话页是唯一该"打完就发"的地方：开了之后
             * Y = 发送、SELECT = 收起（见 dockui_ime_keys 的注释）。
             * 必须在 open 之后调 —— open 会把它复位。 */
            dockui_ime_allow_send(true);
            app_status_set("拼音：选候选上屏，Y 直接发送");
            return;
        }
        if (any_think() && w_hit(&CHAT_BTN_THINK, tx, ty)) {
            think_toggle_latest();
            return;
        }
        /* ★ 语音按钮在聊天格**不判**了 —— 它现在画在键盘格里
         *   （见 render_bottom 的 g_tab == 1）。这里留着判定会造成
         *   "看不见但点得着"：页眉右侧那块位置空着，用户点一下
         *   莫名开始录音，而屏上没有任何按钮提示。 */
    }

    if (down & KEY_SELECT) {
        chat_fill_phrase();
        return;
    }
    /* ★★ 2026-12-27：L / R 切滑轨的处理**已经搬到函数前面**了
     *   （见「滑轨的专属入口」那段）。原来它就写在这里，而上面
     *   `if (g_tab > 0) { ...; return; }` 会把这张屏任何一格的按键
     *   先吞掉 —— 于是"L2 肩键切格"只在第 0 格有效，进了任何一格
     *   就再也不动（用户报的 bug）。搬走而不是复制，避免两处各有一份
     *   环形移动逻辑、以后只改一处。
     *
     *   代价（沿用原来的说明）：这两个键原来绑着「R = 改当前短语」
     *   「L = 导出全部对话」。**功能没删，只是暂时没有快捷键入口**
     *   （函数都还在）。下一轮要补的话，最合适的位置是「更多」菜单 ——
     *   它们是低频动作，不该占着最顺手的肩键。 */
    if (down & KEY_Y) {
        /* ★ 同「键盘」格：走我们自己的输入法（系统键盘没有中文拼音页） */
        chat_ime_enter();
        return;
    }
    if (down & KEY_A) {
        /* ★ 2026-12-06：发送失败之后输入框是**空的**（原文随那次发送一起
         *   清掉了）。这时候用户最自然的动作就是"再按一次发送" ——
         *   原来那样会回一句"说点什么吧"，等于把责任推回给他。
         *   输入框空着 + 上一条失败 = 他要的就是重发。
         *   （输入框里**有**字时不走这条：那可能是他刚打的新话。） */
        if (!g_input[0] && last_send_failed()) {
            app_note("chat: A -> resend (empty input, last send failed)");
            resend(false);
            return;
        }
        do_send();
        return;
    }
    /* ★★ 2026-12-27 用户重新定键位：「十字键不能切换左右」。
     *
     *   十字键四向**全部只操作当前格子的内部内容**（选行、调当前项的值、
     *   项目格挑模型弹窗里换模型等），一律不切滑轨格子；
     *   切滑轨只走肩键 L/R（见上方 L/R 专属入口）。
     *   分工恢复成：十字键 = 下屏当前格内部，L/R = 顶上滑轨，摇杆 = 上屏对话。
     */
    if (down & (KEY_DLEFT | KEY_DRIGHT | KEY_DUP | KEY_DDOWN)) {
        if (down & (KEY_DLEFT | KEY_DRIGHT))
            app_note("chat: dpad(L/R) local, tab=%d", g_tab);
        if (g_think_open >= 0) {
            if (down & (KEY_DUP | KEY_DDOWN))
                think_view_scroll((down & KEY_DDOWN) ? +1 : -1);
            return;
        }
        if (g_tab == 0)
            dockui_keys_opt(down);
        else
            dockui_keys(g_tab - 1, down);
        return;
    }
    /* B 已上移到函数开头统一处理（见那里的长注释）。 */
}

/* 退出对话屏：把键盘格绑着的输入框解掉。
 * 不解绑 = 面板还指着一个"可能已经不是输入框"的地址，
 * 下次谁在别的屏里开键盘格，字就写进了对话屏的静态缓冲里，
 * 而那个屏自己什么都看不见。 */
static void chat_leave(void)
{
    /* ★★ 2026-12-04：这里原来是无条件 `threadJoin(g_asr_th, U64_MAX)`。
     *   两个问题，都真实发生过：
     *     ① 一条卡住的识别请求 → "按 B 想退出"这一下**冻死整屏**
     *        （threadJoin 没有超时接口，它不回来就永远等）；
     *     ② join 完把 busy 置 false、却没有调 asr_apply ——
     *        用户刚说完的那句话就这么静默消失。真机 voice.log 里
     *        的形态是「asr begin 之后没有 asr done」，
     *        而屏上连个"失败"都不给，用户只会觉得"按了没反应"。
     *
     *   现在一个字都不动线程：它写的是本文件的静态缓冲，
     *   人离开这一屏完全无害；回来之后 asr_poll 照常把结果落地。
     *   唯一要守住的是"别在它读 g_out 的时候重新录音"——
     *   那道闸在 ZL 边沿和麦克风钮上（都判 asr_pending()）。
     */
    if (asr_pending())
        app_note("voice: asr still running on leave (lands on re-enter)");

    /* ★★ 2026-12-05：**正在录音就把它停掉**（B-35）。
     *
     *   原来离屏不碰采集层：用户按住 ZL 的同时按 B 退出去，MICU 会一直
     *   采样，环缓冲继续被填 —— 一边白耗电，一边把"这一次的录音"变成
     *   回来时的一段陈旧音频（正是"发的是以前的内容"那种体感）。
     *   而且 g_rec 还停在 true，回来再按 ZL 会被"已在录"的闸挡住。
     *
     *   这里丢弃而不是收尾上传：人是**离开这一屏**了，不是说完松手 ——
     *   把他半句话悄悄发出去，比丢掉更失礼。 */
    if (g_rec) {
        voice_stop();
        g_rec = false;
        g_asr_armed = false;
        app_note("voice: recording discarded on leave");
    }

    chat_set_tick(NULL, NULL);         /* 离屏即撤销（见 chat_enter） */
    dockui_bind_text(NULL, 0);
    dockui_opt_set_copy(NULL, NULL);   /* 离屏即撤销：别的屏不该看到这一行 */
    dockui_opt_set_jump(NULL, NULL);   /* 第 6 行「回到底部」同理（2026-12-18） */
}

const Screen g_screen_chat = {
    .id            = SCREEN_CHAT,
    .name          = "SCREEN_CHAT",
    .enter         = chat_enter,
    .leave         = chat_leave,
    .render_top    = render_top,
    .render_bottom = render_bottom,
    .handle        = chat_handle,
};
