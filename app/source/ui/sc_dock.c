/*
 * sc_dock.c -- 下屏滑轨（Dock）与四个面板
 *
 * ── 这是什么 ──
 * 下屏底部一条四格滑轨：键盘 / 项目 / 文件 / 浏览。
 * 点一格，上方的面板就换成那一格的内容。滑轨**常驻**，切面板不换屏。
 *
 * ── 为什么做成"一屏 + 四个面板"而不是四个屏 ──
 * 四件事的使用节奏是"来回切"的：打一句话 → 看看文件 → 切个模型 → 再打一句。
 * 做成四个独立屏的话，每次切换都要 push/pop 一次，返回栈越叠越深，
 * 而且用户会丢失"我刚才在文件列表选到第几行"这种上下文。
 * 一个常驻滑轨 + 面板切换，切的是内容不是屏幕 —— 每个面板的状态各自保留。
 *
 * ── 排版为什么这么算 ──
 * 下屏 320×240，可用宽 W_BOT_USABLE=300（左右各 10 边距）。
 *   内容区   y 24 .. 166
 *   滑轨     y 172 .. 212（高 40）
 *   提示行   y 218 起
 * 四格：每格 72 宽、间隔 4 → 4*72 + 3*4 = 300，正好铺满。
 * ★ 滑轨矩形和面板矩形都由**同一个函数**算（rail_rect / row_rect），
 *   绘制与命中判定同源，不会出现"看着能点、点不到"。
 *
 * ── 键盘这一格为什么先接系统软键盘 ──
 * 3DS 的系统软键盘**没有拼音输入法**（日版/美版固件都没有）。
 * 所以"中文输入"不是一个开关，而是要自己写一个拼音输入法（词库 + 候选 +
 * 自绘键盘）。那是一个独立模块（shared/ime.*），不在这一屏里硬塞 ——
 * 塞进去的结果是两边都做不完整。这一格现在做的是：
 *   · 调系统键盘输入（英文/数字/符号，可用）
 *   · 把结果送到对话输入框
 * 中文输入走同屏的语音入口，或等 IME 模块接上。
 */

#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

#include "app.h"
#include "screen.h"
#include "uistr.h"
#include "widgets.h"
#include "html.h"
#include "input.h"
#include "ime.h"
#include "dock_ui.h"
#include "statpanel.h"

#include "projects.h"
#include "provider.h"
#include "actions.h"
#include "keystore.h"
#include "actfile.h"

/* ------------------------------------------------------------------ 布局 */

#define RAIL_Y      DOCKUI_RAIL_Y
#define RAIL_H      DOCKUI_RAIL_H
#define RAIL_GAP    DOCKUI_RAIL_GAP
#define RAIL_W      DOCKUI_RAIL_W

#define PANEL_Y0     46.0f
#define PANEL_BOT   205.0f

#define ROW_H        24.0f
#define ROW_GAP       2.0f
#define ROW_Y0       54.0f

enum { PANEL_KEY = 0, PANEL_PROJ, PANEL_FILE, PANEL_BROWSE, PANEL_STAT, PANEL_N };

static int  g_panel = PANEL_KEY;
static int  g_sel   = 0;          /* 各面板共用一个"当前行"，切面板时重置 */

/* ★★ 2026-10-26 用户要求：「删除项目的时候要有弹窗，加红色按钮确认」。
 *
 *   原来「×」和 SELECT 都是**当场就删**：一次误触就少一个任务，
 *   连带它的聊天记录（proj_remove 里会调 chat_drop_project 把历史文件整体前移）。
 *   删掉的任务名和对话都回不来，而手指在 320px 的屏上很容易点偏。
 *
 *   >= 0 = 正在确认删这一行；-1 = 没有弹窗。
 *   ⚠️ 弹窗期间它是**模态的**：其它按键一律不理，否则"确认框开着，
 *      用户按 A 以为在确认，其实去切了任务"。 */
static int  g_proj_del = -1;

/* 弹窗里两个按钮的矩形（渲染与命中共用，别各算一套）。 */
static const Rect PROJ_DEL_BTN_NO  = {  16, 148, 136, 34, 0 };
static const Rect PROJ_DEL_BTN_YES = { 168, 148, 136, 34, 0 };

/* ★ 2026-10-23 真机反馈：「建任务二直接就豆包了，不行 —— 建新任务的时候
 *   会让你选择是哪一个模型」。
 *
 *   原先 new_task() 直接绑 `app_cfg()->ai`（当前正在用的那套），
 *   于是用户上一轮用豆包，新建出来的任务就默认是豆包，而他根本没机会选。
 *
 *   >=0 表示「正在为第 g_pick 个任务挑 API」，此时 ←/→ 换、A 确定、B 先这样。
 *   为什么做成"先建出来再挑"而不是"选完才建"：起名已经用掉一个输入框，
 *   再插一个选择流程会让"我只是想新建一个"变成三步；先落地再挑，
 *   用户按 B 也能拿到一个可用的默认任务（只是没换模型）。 */
static int  g_pick  = -1;

/* ------------------------------------------------------------------ 键盘面板 */
#define DOCK_TEXT_MAX 256
static char g_text[DOCK_TEXT_MAX];

/* ★★ 文本落点（2026-10-24）。
 *
 *   这个面板最早是独立"工作台"屏上的一个格子，文字存在自己的 g_text 里。
 *   后来它被搬进对话屏当"键盘格"，问题就来了：**这里有一个文本缓冲，
 *   对话屏还有一个 g_input**，两边谁也看不见谁。于是"送到对话"只能
 *   如实写一句"文字已备好，按 A 进对话继续" —— 它根本没东西可送。
 *
 *   现在由宿主 bind：对话屏进屏时把这里绑到它自己的 g_input。于是
 *   "键盘格"编辑的就是对话那条输入框，不是一个看不见的副本；
 *   「送到对话」也就能真的把消息发出去（send 请求登记在 g_send_req）。
 *
 *   NULL 表示没绑（独立工作台用法），仍用本模块的 g_text。
 *   为什么不用回调：回调会让本模块反过来依赖对话屏；而"按了没发"
 *   这种 bug 一旦出现，靠回调链排查比靠一个布尔量难得多。 */
static char  *g_txt_dst;
static size_t g_txt_cap;

void dockui_bind_text(char *buf, size_t cap)
{
    g_txt_dst = buf;
    g_txt_cap = buf ? cap : 0;
}

/* 当前该读写哪个缓冲。所有 g_text 的用途都必须走这两个函数 ——
 * 漏一处，那一处就会继续读写那个看不见的副本。 */
static char  *txt(void)    { return g_txt_dst ? g_txt_dst : g_text; }
static size_t txt_cap(void){ return g_txt_dst ? g_txt_cap : sizeof g_text; }

/* 「发送」请求：键盘格只负责登记，真正发出去由宿主做（见 dockui_take_send）。
 * 一次登记、一次取走、取走即清 —— 不做队列，因为同一帧按两下 Y
 * 也没有"发两条"的语义。 */
static bool g_send_req;

/* 拼音键盘是否展开。展开时整个下屏让给键盘，候选与字母键都在这里。 */
static bool g_ime;
/* 候选翻页。一屏 6 个，但一个音节最多 16 个候选，
 * 不翻页的话后面的候选**永远够不着**（电脑 就排在第 7 位）。 */
static int  g_cpage;

/* ------------------------------------------------------------------ 文件面板 */
#define DOCK_FILE_MAX 24
typedef struct {
    char     name[64];
    unsigned size;
    int      is_dir;
} DockFile;

static DockFile g_files[DOCK_FILE_MAX];
static int      g_fn;

/* ------------------------------------------------------------------ 浏览面板 */
static HtmlDoc g_doc;
static int     g_top;
static bool    g_loaded;
static char    g_docname[64];

/* ------------------------------------------------------------------ 矩形 */

static Rect rail_rect(int i)
{
    Rect r;
    r.x = (float)W_BOT_MARGIN + (float)i * (RAIL_W + RAIL_GAP);
    r.y = RAIL_Y;
    r.w = RAIL_W;
    r.h = RAIL_H;
    return r;
}

static Rect row_rect(int i)
{
    Rect r;
    r.x = (float)W_BOT_MARGIN;
    r.y = ROW_Y0 + (float)i * (ROW_H + ROW_GAP);
    r.w = (float)W_BOT_USABLE;
    r.h = ROW_H;
    return r;
}

/* 内容区能放几行 */
#define ROW_CAP ((int)((PANEL_BOT - ROW_Y0) / (ROW_H + ROW_GAP)))

/* ---- 任务行右端的「×」删除键（2026-10-24 用户要求）----
 *
 * 用户原话：「再给每个项目加一个可以删除的按钮，就是一个叉。」
 *
 * 为什么**做在行内右侧**而不是另起一列：底屏只有 300px 可用宽，
 * 再开一列会把任务名压到 12 个全角字以内，而任务名本来就允许 7 个字 +
 * 模型名 —— 结果是"名字显示不全"换"删除按钮更好看"，不值。
 *
 * 为什么整行按钮要**收窄**：叉画在行右端，行按钮若不收窄，文字会居中到
 * 叉的下面 —— 看似只是重叠，实际是"最后一个字被叉切掉半边"，
 * 用户会以为任务名就长那样。
 *
 * ⚠️ 触摸判定的顺序必须是**先叉后行**：叉的矩形整个落在行矩形里面，
 *   先判行的话叉永远点不到（点哪儿都是"切项目"）。 */
#define PROJ_DEL_W    24.0f
#define PROJ_DEL_GAP  2.0f

static Rect proj_del_rect(int i)
{
    Rect r = row_rect(i);
    Rect d;

    d.x = r.x + r.w - PROJ_DEL_W;
    d.y = r.y;
    d.w = PROJ_DEL_W;
    d.h = r.h;
    return d;
}

/* 「+ 新建任务」落在第几行（0-based）。
 *
 * 规则：任务按顺序占 0..n-1，按钮紧接着它们；但**最多占到 ROW_CAP-1**，
 * 也就是最后一行永远留给按钮 —— 否则任务一多，按钮就被挤出可见区，
 * 用户又回到"找不到新建"的老问题上。
 *
 * ★ 渲染和触摸**必须**共用这一个函数。分开各算一次是这类布局最常见的
 *   错法：改了一处没改另一处，表现是"按钮画在这儿、点了没反应"。
 */
static int proj_new_row(void)
{
    int n    = projects_count();
    int last = ROW_CAP - 1;
    return (n < last) ? n : last;
}

/* ------------------------------------------------------------------ 文件列表 */

static void scan_files(void)
{
    DIR *d;
    struct dirent *e;
    const char *base = actions_dir();

    g_fn = 0;
    d = opendir(base);
    if (!d)
        return;

    while ((e = readdir(d)) != NULL && g_fn < DOCK_FILE_MAX) {
        struct stat st;
        char full[192];

        if (e->d_name[0] == '.')
            continue;                    /* .trash / . / .. 都不列 */

        snprintf(full, sizeof full, "%s/%s", base, e->d_name);
        if (stat(full, &st) != 0)
            continue;

        snprintf(g_files[g_fn].name, sizeof g_files[g_fn].name,
                 "%s", e->d_name);
        g_files[g_fn].size   = (unsigned)st.st_size;
        g_files[g_fn].is_dir = S_ISDIR(st.st_mode);
        ++g_fn;
    }
    closedir(d);
}

static void open_doc(const char *name)
{
    char path[192];

    snprintf(path, sizeof path, "%s/%s", actions_dir(), name);
    g_loaded = html_parse_file(path, &g_doc);
    g_top = 0;
    snprintf(g_docname, sizeof g_docname, "%s", name);

    if (g_loaded && g_doc.count > 0) {
        g_panel = PANEL_BROWSE;
        g_sel = 0;
        app_status_set("%s · %d 行", g_docname, g_doc.count);
    } else {
        app_status_set("打不开 %s（不是文本 / 空文件）", name);
    }
}

/* 删到 .trash 而不是真删 —— 与 file.delete 动作同一个语义：
 * 用户点错了还能从电脑上捞回来。 */
/* ★★ 2026-12-04：给用户一个**自己就能点**的清空回收站。
 *
 *   之前回收站只能靠 AI 请求 trash.purge 才清得掉 —— 用户想清的时候
 *   没有任何入口，只能来问我。而"沙箱回收站满了"这句话模型还会自己
 *   瞎编（代码里**根本没有容量上限这回事**，见下方注释）。
 *
 *   两步：第一次 SELECT 只提示、第二次才真删。
 *   为什么一定要两步：这个动作**没有副本可退**，而"回收站"三个字本身
 *   就让人以为删了还能捞回来。和 file.delete 的上膛是同一条规矩。
 *
 *   ⚠️ 状态只活在这一屏的按键帧里：按任何别的键、或离开面板都会清掉。 */
static bool g_purge_armed;

static void trash_file(const char *name)
{
    char src[192], dst[192];

    snprintf(src, sizeof src, "%s/%s", actions_dir(), name);
    snprintf(dst, sizeof dst, "%s/.trash/%s", actions_dir(), name);

    if (rename(src, dst) == 0) {
        app_status_set("已移到回收站：%s", name);
        app_note("dock: trash %s", name);
    } else {
        /* 目录可能不存在 —— 建一次再试。 */
        char tdir[192];
        snprintf(tdir, sizeof tdir, "%s/.trash", actions_dir());
        mkdir(tdir, 0777);
        if (rename(src, dst) == 0) {
            app_status_set("已移到回收站：%s", name);
            app_note("dock: trash %s (created .trash)", name);
        } else {
            app_status_set("移不动 %s（可能被占用）", name);
        }
    }
    scan_files();
}

/* ------------------------------------------------------------------ 项目面板 */

/* 切换项目 = 把它的 provider/model 写进 cfg 并落盘。
 * 这一层必须留在 app 侧：shared/projects.c 不依赖 AppConfig（见 projects.h）。 */
/* 删掉第 i 个任务。触摸「×」和 SELECT 键共用这一条路。
 *
 * ★ 为什么必须抽出来：删任务不只是"从表里去掉一行"，还有两件连带的事 ——
 *   ① 每个任务有一份自己的对话历史，文件名按**序号**编（chat_p0/p1/…）。
 *      删掉中间那个，后面所有任务的序号都会前移，文件不跟着挪的话
 *      "任务丙"就会读到"任务乙"的历史 —— 屏幕上完全看不出错。
 *   ② 当前上屏显示的可能正是被删那个项目的内容，删完必须重载。
 *   这两件事只要漏一处，表现都是"数据错了但不报错"，比崩溃难查得多。
 *   所以只留这一个入口：谁想删任务都走这里，不许直接调 projects_remove。 */
/* 定义在下面（它要用 projects_select / chat_reload_project 等）；
 * proj_remove 删完要重载，所以先声明。 */
static void apply_project(int i);

static void proj_remove(int i)
{
    int total = projects_count();

    if (i < 0 || i >= total)
        return;
    if (total <= 1) {
        /* 面板会变成空壳，所以不许删到 0。UI 上这一格是禁用态，
         * 这里再挡一次是因为按键路径也能进来（SELECT）。 */
        app_status_set("至少要留一个任务");
        return;
    }
    if (!projects_remove(i)) {
        app_status_set("删除失败（写卡）");
        return;
    }

    /* 历史文件跟着挪（total 是**删之前**的个数，函数内部要拿它算挪几个） */
    extern void chat_drop_project(int idx, int total);
    chat_drop_project(i, total);

    /* 光标跟着"同一个任务"走：删的是它上面那行就上移一格。
     * 不减的话"删掉第一行"会让高亮跳到下一个任务上 ——
     * 看起来像"删完之后程序自己选了另一个"，而用户只想删掉不要的那个。 */
    if (g_sel > i)
        --g_sel;
    if (g_sel >= projects_count())
        g_sel = projects_count() - 1;

    /* ★★ 2026-12-05：**删完必须重载一次当前项目**（B-24）。
     *
     *   projects_remove 已经把 s_active 跟着修好了（删掉上面的那一条时
     *   活动项序号要前移），但那只改了"指向谁"，没改"用着谁"：
     *   配置里的 provider/model 还是删之前那份，屏上的历史也还是旧的。
     *   不重载的话，用户看到的是"高亮在丙、模型是乙的、消息写进丙"。
     *
     *   走 apply_project 而不是只调 chat_reload_project：它两件事都做
     *   （写配置 + 让对话屏换历史），而且"当前项目"的唯一入口就是它。
     *   状态行放在最后写，覆盖掉 apply_project 那句"当前项目：…" ——
     *   用户刚按的是删除，屏上该先说"删掉了"。 */
    apply_project(projects_active());

    app_status_set("已删除（当前 %d 个）", projects_count());
}

static void apply_project(int i)
{
    const Project *p = projects_at(i);
    AppConfig *c = app_cfg();

    if (!p || !c)
        return;

    if (!projects_select(i)) {
        app_status_set("项目已切换，但写卡失败（下次开机可能回退）");
        app_note("dock: project %d select save FAILED", i);
    }

    snprintf(c->ai.provider, sizeof c->ai.provider, "%s", p->provider);
    snprintf(c->ai.model, sizeof c->ai.model, "%s", p->model);
    config_save(c);

    /* ★★ 切完任务，**上屏立刻换成这个任务的历史**（2026-10-24）。
     *
     *   用户原话：「选择新项目后，上屏的页面没有变化，没有进入新项目的空间；
     *   打开新项目的时候，也要看到那个项目之前做的内容。」
     *
     *   在那之前，这里只改了 provider/model —— 对话历史是同一条
     *   chat.json，于是"换项目"在屏幕上等于什么都没发生。
     *   现在每个任务一份记录（见 shared/chatlog.c 的 chatlog_set_slot），
     *   这里切完顺手让它重载，用户不用退出去再进来才看到变化。
     *
     *   为什么不做成"下次进屏再生效"：用户的操作是"点这个项目"，
     *   界面对这一下的回应必须**在这一下**发生。让人再退再进一次，
     *   他只会得出"点了没用"的结论。 */
    extern void chat_reload_project(void);
    chat_reload_project();

    app_status_set("当前项目：%s（%s）", p->name, p->provider);
    app_note("dock: project %d -> %s / %s", i, p->provider, p->model);
}

/* 把当前项目的服务商切到下一条（provider 表是编译期常量，见 provider.h）
 *
 * ★ 现在任务面板的 X 走的是 cycle_task_api（只在**已添加的 API** 里转），
 *   这个函数保留作备用：它的语义是"遍历全部服务商（不管有没有 Key）"，
 *   有时用户就是想先切过去、再被带去配 Key（服务目录那条路就是这心思）。 */
__attribute__((unused))
static void cycle_project_provider(int i)
{
    const Project *p = projects_at(i);
    const ProviderDef *cur;
    int n = 0, idx = 0;

    if (!p)
        return;

    while (provider_at(n))
        ++n;
    if (n == 0) {
        app_status_set("没有可选服务商");
        return;
    }

    cur = provider_find(p->provider);
    if (cur) {
        for (int k = 0; k < n; ++k) {
            if (provider_at(k) == cur) { idx = k; break; }
        }
    }
    idx = (idx + 1) % n;

    {
        const ProviderDef *nx = provider_at(idx);
        projects_set_ai(i, nx->name, nx->default_model ? nx->default_model : "");
        if (i == projects_active())
            apply_project(i);            /* 改的是当前项 → 立刻生效 */
        app_status_set("%s → %s", p->name, nx->name);
    }
}

/* --------------------------------------------------------------------------
 * 任务 ⇄ 已添加的 API
 *
 * ★ 用户的原话是"每个任务用不同的模型，而且模型是**已添加的 API**"。
 *   所以模型不是让用户在一个长列表里翻 provider.default_model，
 *   而是**只从已经存了 Key 的那几条里挑** —— 没 Key 的选了也发不出去。
 *
 * 数据流：
 *   keystore 条目 = { name, provider, model, key }   （keys.json，用户已添加的）
 *   任务(project) = { name, provider, model }        （projects.txt，绑定到某条 API）
 *
 * ★ 为什么任务里存 provider+model 而不是存 keystore 的条目名：
 *   keystore 的条目可以被删/改名，任务存名字就会在下次开机变成一个
 *   指不到人的引用（而且没有提示）。存 provider+model 是**自包含**的，
 *   Key 由 keystore 的"激活条目"统一提供 —— 只要那家的 Key 还在，任务就能用。
 * ----------------------------------------------------------------------- */

/* 已添加的 API 条目数（只数"真的有 Key"的 —— 空 Key 条目是废条目）。 */
static int api_ready_count(void)
{
    int n = 0;
    for (int i = 0; i < keystore_count(); ++i) {
        const KeyEntry *e = keystore_at(i);
        if (e && e->key[0])
            ++n;
    }
    return n;
}

/* 第 k 个"可用"条目（k 是 0..api_ready_count()-1）。没有返回 NULL。 */
static const KeyEntry *api_ready_at(int k)
{
    for (int i = 0; i < keystore_count(); ++i) {
        const KeyEntry *e = keystore_at(i);
        if (e && e->key[0]) {
            if (k == 0)
                return e;
            --k;
        }
    }
    return NULL;
}

/* ★ 把一个任务切到"下一个已添加的 API"。
 *   这一步同时改 provider、model，并把 keystore 的激活条目指过去 ——
 *   三件事必须一起做：只改 provider 不改激活条目的话，对话屏进屏时
 *   「keystore 激活 > config」的优先级会把这次切换静默盖掉。
 *   （sc_chat.c 的 chat_enter 里那段注释就是讲这个坑的。） */
static void task_set_api(int proj_idx, const KeyEntry *e)
{
    const Project *p = projects_at(proj_idx);

    if (!p || !e)
        return;

    projects_set_ai(proj_idx, e->provider, e->model[0] ? e->model : "");
    keystore_set_active(e->name);

    if (proj_idx == projects_active())
        apply_project(proj_idx);

    app_status_set("任务「%s」→ %s / %s", p->name, e->provider,
                   e->model[0] ? e->model : "(默认)");
    app_note("dock: task %d api -> %s (%s/%s)", proj_idx, e->name,
             e->provider, e->model);
}

/* 切到下一个可用 API 条目。没有可用条目时明确报出来，
 * 并且**引导去加一个** —— 只说"没有"用户不知道下一步该干什么。 */
static void cycle_task_api(int proj_idx, int delta)
{
    const Project *p = projects_at(proj_idx);
    int n = api_ready_count();
    int cur = -1;

    if (!p)
        return;

    if (n <= 0) {
        app_status_set("还没有添加过 API —— 去「更多 → API 管理」加一个");
        app_note("dock: cycle api, none added (keystore=%d)", keystore_count());
        return;
    }

    /* 找当前条目：provider 和 model 都对得上才算（同 provider 可以有
     * 多条不同模型的条目，比如 deepseek-chat 和 deepseek-reasoner）。 */
    for (int k = 0; k < n; ++k) {
        const KeyEntry *e = api_ready_at(k);
        if (e && strcmp(e->provider, p->provider) == 0 &&
            strcmp(e->model, p->model) == 0) {
            cur = k;
            break;
        }
    }

    /* 找不到就从头开始（delta 为负时从末尾开始，保持"往回切"的直觉） */
    if (cur < 0)
        cur = (delta > 0) ? -1 : 0;

    cur = (cur + delta + n * 2) % n;
    task_set_api(proj_idx, api_ready_at(cur));
}

/* 改任务名。名字只是标签，不影响请求 —— 但它是**找回自己那件事**的唯一线索，
 * 所以必须能改（用户原话："任务可以更改任务"）。 */
static void rename_task(int proj_idx)
{
    const Project *p = projects_at(proj_idx);
    char buf[PROJ_NAME_MAX + 1];

    if (!p)
        return;

    snprintf(buf, sizeof buf, "%s", p->name);
    if (!ui_input_text("任务名字", buf, PROJ_NAME_MAX - 1, buf, sizeof buf)) {
        app_status_set("没改名");
        return;
    }
    if (!buf[0]) {
        app_status_set("名字不能为空");
        return;
    }

    /* projects_set_ai 只改 provider/model，名字要单独写。
     * projects.c 没有改名接口 —— 用"删+加"会打乱 active 下标，
     * 所以这里直接补一个改名的接口太绕；项目表本身就是内存里的数组，
     * 通过 remove/add 会丢顺序。因此用 set_ai 的姊妹函数（见 projects.h）。 */
    if (projects_rename(proj_idx, buf)) {
        if (proj_idx == projects_active())
            apply_project(proj_idx);
        app_status_set("已改名为「%s」", buf);
        app_note("dock: task %d rename -> %s", proj_idx, buf);
    } else {
        app_status_set("改名写卡失败");
    }
}

/* 播报"正在为哪个任务挑哪套 API"。 */
static void announce_pick(void)
{
    const Project *p = projects_at(g_pick);

    if (!p)
        return;
    app_status_set(S(S0935), p->name, p->provider,
                   p->model[0] ? p->model : S(S0923));
}

/* ---- 与「选 API」页（SCREEN_PICKAPI）的桥 ---- */

int dockui_pick_target(void)
{
    return g_pick;
}

/* 把第 k 套"可用 API"绑给正在挑的那个任务。
 * 返回 false = 没在挑 / 下标越界，调用方据此决定要不要提示。 */
bool dockui_pick_apply(int k)
{
    const KeyEntry *e = api_ready_at(k);
    Project *p;

    if (g_pick < 0 || !e)
        return false;

    task_set_api(g_pick, e);

    p = projects_at(g_pick);
    if (p)
        app_status_set(S(S0954), p->name, p->provider,
                       p->model[0] ? p->model : S(S0923));

    g_pick = -1;
    return true;
}

void dockui_pick_cancel(void)
{
    /* 取消 = 就用 new_task 时绑的那套默认。**不清任务**：
     * 用户已经起好名字了，半路按 B 就把他刚建的条目删掉太粗暴。 */
    g_pick = -1;
}

/* 新建任务：名字 + 默认绑定"当前正在用的那条 API"。
 * ★ 为什么默认绑当前 API：用户新建任务时多半想"还是用这套 API，只是换个用途"。
 *   一上来就让他再选一次模型是多余的动作，之后按 X 就能换。 */
static void new_task(void)
{
    AppConfig *c = app_cfg();
    char name[PROJ_NAME_MAX + 1];
    int  i;

    if (projects_count() >= PROJ_MAX) {
        app_status_set("最多 %d 个任务，先删一个", PROJ_MAX);
        return;
    }

    snprintf(name, sizeof name, "任务%d", projects_count() + 1);
    if (!ui_input_text("新任务名字", name, PROJ_NAME_MAX - 1, name, sizeof name)) {
        app_status_set("已取消");
        return;
    }
    if (!name[0]) {
        app_status_set("名字不能为空");
        return;
    }

    i = projects_add(name,
                     c ? c->ai.provider : "deepseek",
                     c ? c->ai.model : "");
    if (i < 0) {
        app_status_set("新建失败（写卡）");
        return;
    }

    /* 新建的立刻切过去 —— 用户刚起完名字，期待的就是"现在在这个任务里"。 */
    g_sel = i;
    apply_project(i);

    /* ★★ 2026-10-23 第二轮反馈：「横幅不行，会被遮挡。就是点进去会跳转一个
     *   页面，让你选更直白」。
     *
     *   横幅只能挤在项目列表上方那一行，列表一多就把字压掉；
     *   而且 ←/→ 循环看不到"一共有几套、各自是什么"。
     *   改成**跳转到一个真正的列表页**（SCREEN_PICKAPI），一次看全。
     *
     *   一个都没有时不跳（跳过去也是空页），只提示去配。 */
    if (api_ready_count() > 0) {
        g_pick = i;
        app_push(SCREEN_PICKAPI);
    } else {
        app_status_set(S(S0934));
    }
    app_note("dock: task add %d -> %s", i, name);
}

/* ------------------------------------------------------------------ 渲染 */

static const char *panel_name(int p)
{
    switch (p) {
        case PANEL_KEY:    return "键盘";
        case PANEL_PROJ:   return "项目";
        case PANEL_FILE:   return "文件";
        case PANEL_BROWSE: return "浏览";
        case PANEL_STAT:   return "状态";
        default:           return "?";
    }
}

static void render_top(void)
{
    float y = (float)W_TOP_CONTENT_Y;

    w_bot_header(panel_name(g_panel));

    switch (g_panel) {
    case PANEL_KEY:
        y = w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE,
                   "输入的文字会留在这里，按「送到对话」才发出去。",
                   w_c(C_SLOT_FG), TEXT_LINE_H);
        y += 4;
        if (txt()[0])
            w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE, txt(),
                   w_c(C_SLOT_ACCENT), TEXT_LINE_H);
        else
            w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE, "（还没输入）",
                   w_c(C_SLOT_MUTED), TEXT_LINE_H);
        break;

    case PANEL_PROJ: {
        int n = projects_count(), act = projects_active();
        char line[96];
        y = w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE,
                   "Y 新建 · START 改名 · X 换模型 · A 切换 · SELECT 删除",
                   w_c(C_SLOT_MUTED), TEXT_LINE_H);
        y += 2;
        for (int i = 0; i < n; ++i) {
            const Project *p = projects_at(i);
            snprintf(line, sizeof line, "%s %s  ·  %s / %s",
                     i == act ? "▶" : "  ", p->name, p->provider,
                     p->model[0] ? p->model : "(默认)");
            y = w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE, line,
                       i == act ? w_c(C_SLOT_ACCENT) : w_c(C_SLOT_FG),
                       TEXT_LINE_H);
        }
        if (n == 0)
            w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE,
                   "还没有任务", w_c(C_SLOT_MUTED), TEXT_LINE_H);
        break;
    }

    case PANEL_FILE: {
        char line[64];
        snprintf(line, sizeof line, "%s  ·  %d 个文件", actions_dir(), g_fn);
        y = w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE, line,
                   w_c(C_SLOT_MUTED), TEXT_LINE_H);
        y += 4;
        w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE,
               "A 打开 / X 移到回收站 / Y 刷新。删除是可恢复的。",
               w_c(C_SLOT_FG), TEXT_LINE_H);
        break;
    }

    default:
        w_wrap((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE,
               g_loaded ? g_docname : "（没有打开的文档）",
               w_c(C_SLOT_ACCENT), TEXT_LINE_H);
        break;
    }

    w_top_footer(app_status(), "");
}


/* ------------------------------------------------------------------ 拼音键盘
 *
 * ── 布局 ──
 *   候选行   y 18..44   （6 个，可触摸）
 *   输入回显 y 46..64
 *   字母三行 y 68 / 100 / 132（高 28）
 *   动作行   y 170..204  [退格] [上屏] [完成]
 *
 * ★ 键宽 28、间隙 2 —— 10 个键正好 298 宽度，铺满 300 可用宽。
 *   再宽一点就会溢出右边界，而溢出的部分**看得见点不到**。
 * ★ 三行字母按 QWERTY 排，不是按字母序：会打字的人凭肌肉记忆找键，
 *   换成字母序反而每个字都要重新找。
 */

/* ---- 拼音键盘几何（下屏 240 高，全程别越 240）----------------------------
 *   候选行   y  10 .. 36   （6 个，48 宽 + 2 隙 = 298，铺满）
 *   页码     y  38
 *   输入回显 y  58 .. 76
 *   字母 3 行 y  80 / 112 / 144  （每行 28 高 + 4 隙）
 *   动作行   y 178 .. 212
 *   提示     y 214
 * ★ 早先 ROW_Y0=68 配 DY=32、动作行 170，是**面板内容上移之前**的坐标；
 *   面板整体下移 22 之后就没跟着改，动作行压到 204 之外，
 *   提示行 210 直接出屏 —— 用户看到的"输入法有问题"就是这个：底部按钮点不到。
 */
/* ★★ 2026-10-27：键盘从 3 行 a-z 扩成 **4 行 + 符号页**。
 *
 *   原来只有小写字母 —— 于是 **API Key / 网址根本打不出来**：
 *   `sk-bjeb...`（要 `-`）、`https://api.x.com/v1`（要 `:` `/` `.`）、
 *   数字一个都没有。这就是"添加 API 只能用系统键盘（模拟器里弹窗、脚本够不着）"
 *   的根因，也是用户说"中文输入法没搞定"里最实际的那一半。
 *
 *   页面分工：
 *     ABC 页：qwerty / asdf / zxc + **数字行**
 *     符号页：常用符号三行 + 数字行（`123` 键切换）
 *   空格、退格、上屏都进动作行，四个按钮 —— 一行放得下（4×72 + 3×4 = 300）。 */
static const char *const IME_ROWS[4] = {
    "qwertyuiop",
    "asdfghjkl",
    "zxcvbnm",
    "1234567890",
};

/* 符号页（三行符号 + 数字行）。GB2312 之外的 ASCII 都能打到，
 * 够填 URL / Key / 模型名 / 正则之外的绝大多数场景。 */
static const char *const IME_SYM[4] = {
    ".,-_/:@?&",
    "=+*#%()[]",
    "\"'<>|~$;",
    "1234567890",
};

static bool g_sym_page;      /* false = ABC，true = 符号 */

#define IME_KEY_W   28.0f
#define IME_KEY_GAP  2.0f
#define IME_KEY_H   26.0f
#define IME_ROW_Y0  64.0f       /* 4 行 × (26+4) = 64..180 */
#define IME_ROW_DY  30.0f
#define IME_CAND_Y   8.0f
#define IME_CAND_H  26.0f
#define IME_CAND_W  48.0f
#define IME_CAND_N   6          /* 一屏显示几个候选 */
#define IME_ROW_N    4
#define IME_ACT_Y  184.0f

static const char *ime_row(int row)
{
    return g_sym_page ? IME_SYM[row] : IME_ROWS[row];
}

static Rect ime_key_rect(int row, int col)
{
    int n = (int)strlen(ime_row(row));
    float total = (float)n * IME_KEY_W + (float)(n - 1) * IME_KEY_GAP;
    float x0 = (float)W_BOT_MARGIN + ((float)W_BOT_USABLE - total) / 2.0f;
    Rect r;
    r.x = x0 + (float)col * (IME_KEY_W + IME_KEY_GAP);
    r.y = IME_ROW_Y0 + (float)row * IME_ROW_DY;
    r.w = IME_KEY_W;
    r.h = IME_KEY_H;
    return r;
}

static Rect ime_cand_rect(int i)
{
    Rect r;
    r.x = (float)W_BOT_MARGIN + (float)i * (IME_CAND_W + IME_KEY_GAP);
    r.y = IME_CAND_Y;
    r.w = IME_CAND_W;
    r.h = IME_CAND_H;
    return r;
}

/* 动作行 5 个：页面切换 / 空格 / 退格 / 上屏 / 发送（5×56 + 4×5 = 300）。
 *
 * ★ 2026-11-18：从 4 个扩到 5 个，加的就是「发送」。
 *   原来这一行只有"上屏"，发出去必须先按 B 收起键盘、再回聊天格找发送键 ——
 *   用户的原话是「打完了发不上去，我只有退到主页面后才能发送」。
 *   一个输入法没有"发送"这一格，就是逼人绕路。 */
static Rect ime_act_rect(int i)
{
    static const float ws[5] = { 56.0f, 56.0f, 56.0f, 56.0f, 56.0f };
    Rect r;
    r.x = (float)W_BOT_MARGIN + (float)i * (56.0f + 5.0f);
    r.y = IME_ACT_Y;
    r.w = ws[i];
    r.h = 30.0f;
    return r;
}

/* ★ 上屏目标。NULL = 写工作台面板的 g_text（老行为）；
 *   宿主屏可以 bind 到自己的输入框（对话页的 g_input）。
 *   cap 是那个缓冲的**字节**容量，用来做"写不下就整字拒绝"。 */
static char  *g_ime_dst;
static size_t g_ime_cap;

void dockui_ime_bind(char *buf, size_t cap)
{
    g_ime_dst = buf;
    g_ime_cap = buf ? cap : 0;
}

/* 当前上屏目标（没 bind 就是工作台面板的 g_text）—— 回显要用它。 */
static const char *ime_dst_now(void)
{
    return g_ime_dst ? g_ime_dst : txt();
}

/* 取字符串的**尾部**，按**像素**装进 avail_px，切点对齐到 UTF-8 码点起点。
 *
 * 为什么是尾部不是头部：输入框里的字越打越多，用户想看的是"我刚打的
 * 那几个字进去了没有"，而不是这句话的开头。行宽只有 300px、还是左对齐
 * 画的，所以溢出时被砍掉的是右边 —— 那正好要把有限的宽度留给尾部。
 *
 * 为什么按像素而不是按字节：一个汉字 16px、一个字母 8px，按字节切
 * 在"中文夹英文"的句子上会时松时紧，松的时候整行顶出右边缘，
 * 被护栏记成溢出（w_overflow_last 会一直挂着这一行）。 */
static const char *ime_tail_px(const char *s, int avail_px)
{
    int n = (int)strlen(s);
    int used = 0;
    int i = n;

    if (avail_px <= 0)
        return s + n;

    /* 从尾部往前按码点累加宽度 */
    while (i > 0) {
        int  start = i - 1;
        char cp[8];
        int  len, cw;

        while (start > 0 && ((unsigned char)s[start] & 0xC0) == 0x80)
            --start;

        len = i - start;
        if (len > (int)sizeof cp - 1)
            len = (int)sizeof cp - 1;
        memcpy(cp, s + start, (size_t)len);
        cp[len] = '\0';

        cw = text_width(cp);
        if (used + cw > avail_px)
            break;
        used += cw;
        i = start;
    }
    return s + i;
}

/* ---- 通用行内编辑器（2026-10-27）----------------------------------------
 *
 * 为什么要有这一层：`ui_input_text` 走 system swkbd，而**模拟器里它会弹一个
 * Qt 窗口，验收脚本够不着**（见 input.h 的记录）—— 结果"添加 API"这条最
 * 需要自动化的流程，恰恰是唯一没法自动化的。
 *
 * 现在只要是"在这台机器上填一行字"，都可以用这里：
 *   dockui_ime_open(buf, cap, 标题) → 用户（或脚本）往 buf 里写 → close
 * 界面上就是现在这套自绘键盘（已支持数字/符号/空格），**不再弹系统键盘**。
 */
static bool   g_ime_edit;      /* true = 处于"编辑某个具体字段"的状态 */
static char   g_ime_title[40];

/* 宿主允许在键盘里直接发送吗？
 *
 * 只有对话页该开 —— 那里"打完就发"才是主流程。设置页/Key 编辑页的
 * 键盘是"填一格然后回车"的语义，Y 在那里本来就该是空格，贸然改成
 * 发送等于把一个输入框搞坏。所以这是个**显式开关**，默认关，
 * 由 dockui_ime_allow_send() 打开，ime_open/close 时复位。 */
static bool   g_ime_sendable;

/* ★★ 2026-12-08 用户要的「按键要有反馈」（明确说过不要震动）。
 *
 * 为什么不能只靠现成的 W_BTN_PRESSED：
 *   那个状态画的是"手指此刻还按在屏幕上"。而触摸点击从按下到抬起
 *   常常只有 60~100ms（4~6 帧）—— 抬起来立刻恢复，眼睛几乎捕捉不到；
 *   物理键（A/X/Y/SELECT）更是**完全没有**反馈，因为那几格按钮
 *   从来不知道"刚刚被按过"。
 *
 * 做法：记住「最后按的是哪一格 + 按下时刻」，在 130ms 内继续按
 *   "按下"的样子画（整格变成主色 + 下沉）。130ms 是眼睛能看清、
 *   又不会拖到影响下一个字的长度。主循环每帧都重绘，到点自然恢复，
 *   所以不需要定时器，也不会留下"某个键一直亮着"的残影。
 *
 * 为什么用编号而不是 Rect 做键：同一格在翻页/切符号页之后位置会变，
 *   而"刚刚按的是第几号键"与位置无关。
 *
 * ★ New 3DS 本身没有震动马达，所以"不震动"不是省事，是唯一选项；
 *   能给的只有视觉反馈，那就要给到"看得见"。
 */
#define IME_HIT_MS        130
#define IME_ID_KEY(r, c)  ((r) * 32 + (c))
#define IME_ID_CAND(i)    (200 + (i))
#define IME_ID_ACT(i)     (300 + (i))

static int g_ime_hit_id = -1;
static u64 g_ime_hit_ms;

static void ime_flash(int id)
{
    g_ime_hit_id = id;
    g_ime_hit_ms = osGetTime();
}

/* 这一格现在要不要按"按下"的样子画 */
static bool ime_flashing(int id)
{
    if (id < 0 || g_ime_hit_id != id)
        return false;
    return (osGetTime() - g_ime_hit_ms) < IME_HIT_MS;
}

void dockui_ime_allow_send(bool on)
{
    g_ime_sendable = on;
}

/* 这两个定义在后面（ime_append → ime_commit_idx），编辑器 API 先用到它们。 */
static bool ime_append(const char *utf8);
static void ime_commit_idx(int i);

bool dockui_edit_open(char *dst, size_t cap, const char *title)
{
    if (!dst || cap < 2)
        return false;
    dockui_ime_bind(dst, cap);
    g_ime = true;
    g_ime_edit = true;
    g_ime_sendable = false;     /* 编辑字段的键盘不发送，Y 仍是空格 */
    g_send_req = false;
    g_sym_page = false;
    g_cpage = 0;
    ime_reset();
    snprintf(g_ime_title, sizeof g_ime_title, "%s", title ? title : "");
    return true;
}

void dockui_edit_close(void)
{
    g_ime = false;
    g_ime_edit = false;
    g_ime_sendable = false;
    g_send_req = false;
    g_ime_hit_id = -1;          /* 同上：别让下次打开先闪一下 */
    g_ime_title[0] = '\0';
    ime_reset();
}

bool dockui_edit_active(void) { return g_ime && g_ime_edit; }

/* 脚本用：把整串文本**直接注入**目标缓冲（不经过按键，也不进拼音引擎）。
 * 为什么要有它：让"配置一个 API"可以写成一条可复现的脚本，
 * 而不是靠人手一个字一个字点。 */
bool dockui_ime_type(const char *utf8)
{
    char  *dst;
    size_t cap;

    if (!g_ime || !utf8)
        return false;

    /* ★ **替换而不是追加**（2026-10-27 实测踩到）：
     *   第一版是追加，脚本把 "deepseek-chat" 写进原本已是 glm-4-flash 的
     *   模型字段，结果存成了 `glm-4-flashdeepseek-chatsk-...` ——
     *   而屏幕上看只是"一行长文本"，很像"模型名写错了"。
     *   脚本语义就是"把这个字段设成这串"，所以要先清空。 */
    if (g_ime_dst) { dst = g_ime_dst; cap = g_ime_cap; }
    else           { dst = txt();      cap = txt_cap(); }
    (void)cap;
    dst[0] = '\0';

    ime_reset();                 /* 顺手清掉可能残留的拼音串 */
    return ime_append(utf8);
}

/* 把第 i 个候选追加到文本末尾。写不下就整字拒绝（不截半个汉字）。 */
/* 追加一段 UTF-8 字面量（数字、符号、空格、脚本注入的整串）。
 * **不经过拼音引擎** —— 这些字符没有候选，也不该被当成拼音。 */
static bool ime_append(const char *utf8)
{
    char  *dst;
    size_t cap, used, need;

    if (!utf8 || !utf8[0])
        return true;
    if (g_ime_dst) { dst = g_ime_dst; cap = g_ime_cap; }
    else           { dst = txt();      cap = txt_cap(); }

    used = strlen(dst);
    need = strlen(utf8);
    if (used + need + 1 > cap) {
        app_status_set("文本已满（%d 字节）", (int)used);
        return false;
    }
    memcpy(dst + used, utf8, need);
    dst[used + need] = '\0';
    return true;
}

static void ime_commit_idx(int i)
{
    const char *c = ime_cand(i);
    char  *dst;
    size_t cap, used, need;

    if (!c || !c[0])
        return;

    if (g_ime_dst) {
        dst = g_ime_dst;
        cap = g_ime_cap;
    } else {
        dst = txt();
        cap = txt_cap();
    }

    used = strlen(dst);
    need = strlen(c);
    if (used + need + 1 > cap) {
        app_status_set("文本已满（%d 字节），先送到对话清空", (int)used);
        return;
    }
    memcpy(dst + used, c, need);
    dst[used + need] = '\0';
    ime_commit(i, (char[16]){0}, 16);      /* 只为清掉输入串 */
    g_cpage = 0;
}

void dockui_render_ime(void)
{
    int n = ime_cand_count();
    char buf[160];

    /* 候选（按页） */
    {
        int base = g_cpage * IME_CAND_N;
        int pages = (n + IME_CAND_N - 1) / IME_CAND_N;

        if (pages < 1) pages = 1;
        if (g_cpage >= pages) { g_cpage = pages - 1; base = g_cpage * IME_CAND_N; }

        for (int i = 0; i < IME_CAND_N; ++i) {
            Rect r = ime_cand_rect(i);
            int k = base + i;
            /* ⚠️ ime_cand() 可能返回 NULL（引擎内部缓冲失效/该位无候选）。
             * 直接把 NULL 交给 w_button 会**在绘制阶段崩**，而且崩的时候
             * 屏上已经画了一半 —— 看起来像"按了个字母程序就没了"。
             * 2026-10-27 加这层防护：宁可不画，也不崩。 */
            const char *c = (k < n) ? ime_cand(k) : NULL;
            /* 按下反馈：手指正在按，或者刚刚按过（130ms 内）——
             * 后者是这次加的重点，抬手之后还能看见一下。 */
            const bool hit = app_touch_on(&r) || ime_flashing(IME_ID_CAND(i));

            if (c && c[0])
                w_button(&r, c,
                         hit ? (W_BTN_SELECTED | W_BTN_PRESSED)
                             : (k == 0 ? W_BTN_PRIMARY : W_BTN_NORMAL));
            else
                w_button(&r, " ", W_BTN_DISABLED);
        }

        /* 页码原来画在 y=38 左侧，和回显（y=40）撞在一起。
         * 挪到页脚行右侧：那里本来只有一行键位提示，右边是空的。 */
        if (pages > 1) {
            char pg[16];
            snprintf(pg, sizeof pg, "%d/%d", g_cpage + 1, pages);
            w_line((float)(W_BOT_MARGIN + W_BOT_USABLE - 40.0f), 218.0f, 40.0f,
                   pg, w_c(C_SLOT_MUTED));
        }
    }

    /* 回显：**已上屏的字** + 正在拼的拼音。
     *
     * ★★ 2026-11-18 用户反馈：「我输入进去了之后，我无法看到它有没有发送上去」。
     *   原来这一行只画 ime_input()（正在拼的拼音），候选一上屏就变回空白 ——
     *   于是"我刚打的句子到底进没进输入框"在屏幕上是**完全看不出来**的，
     *   更别说判断"发出去了没有"。
     *   现在左边是已上屏内容的尾部，右边用 '|' 接上正在拼的拼音：
     *     你好世界|nihao          ← 上屏了"你好世界"，还在拼 nihao
     *     你好世界                ← 拼完了，按 Y 就能发
     *     |ni                     ← 还没上屏
     *
     * ★ 2026-10-27 的 y 58 → 40 仍然有效：键盘从 3 行扩成 4 行之后
     *   第一行落在 64，回显留在 58 会被字母键压掉一半（实拍只剩上半截）。 */
    {
        const char *pin  = ime_input();
        const char *dst  = ime_dst_now();
        /* 先给拼音留出它实际占的宽度，剩下的全归已上屏的字 ——
         * 这样"拼音打得很长"也不会把整行顶出 300px。 */
        int room = W_BOT_USABLE - text_width(pin) -
                   (pin[0] ? text_width("|") : 0) - 2;
        const char *tail = ime_tail_px(dst, room);

        if (!tail[0] && !pin[0])
            snprintf(buf, sizeof buf, "%s", "（打字母，上屏后按 Y 发送）");
        else
            snprintf(buf, sizeof buf, "%s%s%s", tail, pin[0] ? "|" : "", pin);

        w_line((float)W_BOT_MARGIN, 40.0f, (float)W_BOT_USABLE, buf,
               (pin[0] || tail[0]) ? w_c(C_SLOT_ACCENT) : w_c(C_SLOT_MUTED));
    }

    /* 字母/数字/符号键 */
    for (int row = 0; row < IME_ROW_N; ++row) {
        const char *keys = ime_row(row);
        int len = (int)strlen(keys);
        for (int col = 0; col < len; ++col) {
            Rect r = ime_key_rect(row, col);
            char k[2] = { keys[col], 0 };
            const bool hit = app_touch_on(&r) || ime_flashing(IME_ID_KEY(row, col));

            w_button(&r, k, hit ? (W_BTN_SELECTED | W_BTN_PRESSED) : 0);
        }
    }

    /* 动作行：切页 / 空格 / 退格 / 上屏 / 发送 */
    {
        Rect a0 = ime_act_rect(0), a1 = ime_act_rect(1);
        Rect a2 = ime_act_rect(2), a3 = ime_act_rect(3), a4 = ime_act_rect(4);
        /* 动作键的反馈对物理键尤其重要 —— 那几格没有"手指按在屏幕上"
         * 这个信号，不闪就完全看不出按到了。 */
        const int hit0 = app_touch_on(&a0) || ime_flashing(IME_ID_ACT(0));
        const int hit1 = app_touch_on(&a1) || ime_flashing(IME_ID_ACT(1));
        const int hit2 = app_touch_on(&a2) || ime_flashing(IME_ID_ACT(2));
        const int hit3 = app_touch_on(&a3) || ime_flashing(IME_ID_ACT(3));
        const int hit4 = app_touch_on(&a4) || ime_flashing(IME_ID_ACT(4));

        w_button(&a0, g_sym_page ? "abc" : "123",
                 hit0 ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_NORMAL);
        w_button(&a1, "空格",
                 hit1 ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_NORMAL);
        w_button(&a2, "退格",
                 hit2 ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_NORMAL);
        w_button(&a3, "上屏",
                 hit3 ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_NORMAL);
        /* 最后一格：对话页是「发送」（主色 —— 这是"打完就走"的那一下，
         * 不做成主色的话五个按钮长得一样，用户还得读一遍字才找到出口）；
         * 别的宿主是「收起」（那里"发送"没有意义）。 */
        w_button(&a4, g_ime_sendable ? "发送" : "收起",
                 hit4 ? (W_BTN_SELECTED | W_BTN_PRESSED)
                      : (g_ime_sendable ? W_BTN_PRIMARY : W_BTN_NORMAL));
    }

    /* 提示行：右手边要留给页码，所以只写四个键、不带 "=" 与多余空格。
     * 原来那句 "A=上屏 X=退格 Y=空格 SELECT=完成 B=取消" 实测 291px > 256px，
     * 被护栏记成溢出（右边还压着页码）。B=取消 是常识，省掉。
     *
     * ★ 2026-11-18：对话页的 Y 从"空格"改成"发送"、SELECT 改成"收起"。
     *   屏上写的必须就是按键真正做的事 —— 这一条比省几个像素重要得多。 */
    w_line((float)W_BOT_MARGIN, 218.0f, (float)W_BOT_USABLE - 44.0f,
           g_ime_sendable ? "A上屏 X退格 Y发送 SELECT收起"
                          : "A上屏 X退格 Y空格",
           w_c(C_SLOT_FAINT));
}

bool dockui_ime_touch(int tx, int ty)
{
    int n = ime_cand_count();

    /* 候选（按页） */
    {
        int base = g_cpage * IME_CAND_N;
        for (int i = 0; i < IME_CAND_N; ++i) {
            Rect r = ime_cand_rect(i);
            int k = base + i;
            if (k < n && ime_cand(k) && w_hit(&r, tx, ty)) {
                ime_flash(IME_ID_CAND(i));
                ime_commit_idx(k);
                return true;
            }
        }
    }

    /* 字母 / 数字 / 符号 */
    for (int row = 0; row < IME_ROW_N; ++row) {
        const char *keys = ime_row(row);
        int len = (int)strlen(keys);
        for (int col = 0; col < len; ++col) {
            Rect r = ime_key_rect(row, col);
            if (w_hit(&r, tx, ty)) {
                char ch = keys[col];
                ime_flash(IME_ID_KEY(row, col));
                g_cpage = 0;
                if (ch >= 'a' && ch <= 'z') {
                    /* 字母进拼音引擎（可能要组候选） */
                    if (!ime_push(ch))
                        app_status_set("输入串满了（%d 字母）", IME_INPUT_MAX);
                } else {
                    /* 数字/符号**先上屏当前候选**再追加，否则 "ni1" 会把
                     * 已经打出来的拼音串卡在输入行里，用户以为按键丢了。 */
                    int nc = ime_cand_count();
                    if (nc > 0)
                        ime_commit_idx(0);
                    ime_append((char[2]){ ch, 0 });
                }
                return true;
            }
        }
    }

    /* 动作 */
    {
        Rect a0 = ime_act_rect(0), a1 = ime_act_rect(1);
        Rect a2 = ime_act_rect(2), a3 = ime_act_rect(3), a4 = ime_act_rect(4);
        if (w_hit(&a0, tx, ty)) { ime_flash(IME_ID_ACT(0));
                                  g_sym_page = !g_sym_page; g_cpage = 0; return true; }
        if (w_hit(&a1, tx, ty)) {
            int nc = ime_cand_count();
            ime_flash(IME_ID_ACT(1));
            if (nc > 0) ime_commit_idx(0);
            ime_append(" ");
            return true;
        }
        if (w_hit(&a2, tx, ty)) { ime_flash(IME_ID_ACT(2));
                                  g_cpage = 0; ime_backspace(); return true; }
        if (w_hit(&a3, tx, ty)) { ime_flash(IME_ID_ACT(3));
                                  ime_commit_idx(0); return true; }
        if (w_hit(&a4, tx, ty)) {
            ime_flash(IME_ID_ACT(4));
            /* 还在拼的那一段先上屏，再决定发还是收 ——
             * 不先上屏的话，"ni" 会留在输入串里，发出去的是没有它的半句话。 */
            int nc = ime_cand_count();
            if (nc > 0) ime_commit_idx(0);
            if (g_ime_sendable) g_send_req = true;
            else                g_ime     = false;
            return true;
        }
    }

    return true;      /* 键盘展开时，点空白也不该穿透到别的面板 */
}

void dockui_ime_keys(u32 down)
{
    /* 翻页：L/R 两个键（左右方向键留给"移动光标"的未来用途，
     * 这里先用肩键，不会和任何东西冲突）。 */
    if (down & KEY_L) { ime_flash(IME_ID_ACT(0));
                        if (g_cpage > 0) --g_cpage; return; }
    if (down & KEY_R) { ime_flash(IME_ID_ACT(0)); ++g_cpage; return; }

    /* ★ B 不在这里处理了：宿主屏（sc_chat / sc_keyedit 等）已经在
     *   自己的 handle 最前面统一接管 —— 有输入就先清、没有就退屏。
     *   留在这里会造成"两处各吃一次"，正是真机上"按 B 没反应"的来源。 */
    if (down & KEY_A) { ime_flash(IME_ID_ACT(3)); ime_commit_idx(0); return; }
    if (down & KEY_X) { ime_flash(IME_ID_ACT(2)); g_cpage = 0; ime_backspace(); return; }

    /* ★★ 2026-11-18 用户反馈：「打完了发不上去，我只有退到主页面后才能发送」。
     *
     *   查下来是键位自相矛盾：
     *     · 键盘格的页脚写着「Y 发送」；
     *     · 可一进 IME，Y 被这里吃成"空格"，而且是**看不见的**空格；
     *     · IME 里没有任何发送入口（动作行只有 123/空格/退格/上屏）；
     *     · SELECT 的提示写着"完成"，这里却根本没接 SELECT。
     *   于是用户只能：收起键盘 → 回聊天格 → 再找发送键。
     *   三个自相矛盾叠在一起，出来的就是"发不出去"。
     *
     *   现在（**仅当宿主开了 sendable**，即对话页）：
     *     Y      = 先上屏，再登记发送（宿主这一帧就取走并发出去）
     *     SELECT = 收起键盘（不发送，字留在输入框里，回聊天格按 A 再发）
     *     空格   = 只保留按钮，不再占着 Y
     *   设置页那类"填一格"的键盘不开 sendable，Y 仍是空格 —— 见 g_ime_sendable。 */
    if (g_ime_sendable && (down & KEY_Y)) {
        int nc = ime_cand_count();

        ime_flash(IME_ID_ACT(4));
        if (nc > 0)
            ime_commit_idx(0);
        g_send_req = true;
        return;
    }

    if (g_ime_sendable && (down & KEY_SELECT)) {
        int nc = ime_cand_count();

        ime_flash(IME_ID_ACT(4));
        if (nc > 0)
            ime_commit_idx(0);
        g_ime = false;              /* 只收起键盘；字已经在上屏目标里了 */
        return;
    }

    if (down & KEY_Y) {             /* 非对话页：老行为，Y = 空格 */
        int nc = ime_cand_count();

        ime_flash(IME_ID_ACT(1));
        if (nc > 0)
            ime_commit_idx(0);
        ime_append(" ");
        return;
    }
}

/* 画一格面板的内容（不含滑轨条）。宿主屏也调这个。 */
/* 删除确认弹窗。画在项目行之上（模态），由 dockui_render 的 PROJ 分支最后调。 */
static void proj_del_popup(void)
{
    const Project *p = projects_at(g_proj_del);
    char           title[96];

    /* 压一层浅底当遮罩：不全遮挡，让用户仍能看见"要删的是哪一行"。
     * 用 ACC_LT 而不是纯白 —— 纯白和下面的按钮分不出层次。 */
    r_rect(&(Rect){ 0, 0, (float)R_BOT_W, (float)R_BOT_H, 0 }, w_c(C_SLOT_ACC_LT));

    {
        Rect box = { 8, 52, 304, 140, 0 };
        w_panel(&box, w_c(C_SLOT_BG), w_c(C_SLOT_WARN));
    }

    snprintf(title, sizeof title, S(S0981), (p && p->name[0]) ? p->name : "-");
    w_wrap(20.0f, 60.0f, 280.0f, title, w_c(C_SLOT_FG), TEXT_LINE_H);
    w_wrap(20.0f, 84.0f, 280.0f, S(S0982), w_c(C_SLOT_MUTED), TEXT_LINE_H);

    /* 「取消」普通、「删除」红色，且按钮上写的是动作本身而不是"确定" ——
     * "确定"读不出后果。 */
    w_button(&PROJ_DEL_BTN_NO, S(S0288),
             W_BTN_SELECTED | (app_touch_on(&PROJ_DEL_BTN_NO) ? W_BTN_PRESSED : 0));
    w_button(&PROJ_DEL_BTN_YES, S(S0449),
             W_BTN_DANGER | (app_touch_on(&PROJ_DEL_BTN_YES) ? W_BTN_PRESSED : 0));
}

void dockui_render(int panel)
{
    float x = (float)W_BOT_MARGIN;
    float w = (float)W_BOT_USABLE;

    switch (panel) {
    case PANEL_STAT:
        /* 状态页：帧率 / 主循环占用 / 内存。数据是主循环每帧采的，
         * 这里只负责画（见 statpanel.c 顶部对"为什么没有 GPU%"的说明）。 */
        statpanel_render();
        break;

    case PANEL_KEY: {
        Rect box = { x, 62.0f, w, 56.0f, 0 };
        w_panel(&box, w_c(C_SLOT_ACC_LT), w_c(C_SLOT_ACCENT));
        w_wrap(x + 8, 68.0f, w - 16, txt()[0] ? txt() : "（点下面的按钮输入）",
               txt()[0] ? w_c(C_SLOT_FG) : w_c(C_SLOT_MUTED), TEXT_LINE_H);

        /* 两行两列：上排是"输中文 / 输英文"，下排是"清掉 / 送出去"。
         * 一排放四个会把按钮压到 70px 宽，中文标签就放不下了。 */
        w_button(&(Rect){ x,        126.0f, 146.0f, 36.0f, 0 }, "拼音",
                 W_BTN_PRIMARY);
        w_button(&(Rect){ x + 154.0f, 126.0f, 146.0f, 36.0f, 0 }, "英文键盘",
                 W_BTN_NORMAL);
        w_button(&(Rect){ x,        168.0f, 146.0f, 36.0f, 0 }, "清空",
                 W_BTN_NORMAL);
        w_button(&(Rect){ x + 154.0f, 168.0f, 146.0f, 36.0f, 0 }, "送到对话",
                 W_BTN_NORMAL);
        break;
    }

    case PANEL_PROJ: {
        int n = projects_count();
        int nrow = proj_new_row();      /* 「+ 新建」固定落在这一行 */

        /* 横幅已删（2026-10-23 第二轮）：新建任务改为**跳转选 API 页**，
         * 这里不再需要"正在挑"的提示 —— 挑选过程整个在另一个屏里。 */
        for (int i = 0; i < n && i < nrow; ++i) {
            const Project *p = projects_at(i);
            char label[72];
            /* 两行信息压进一行：任务名 + 模型。模型才是"每个任务用不同模型"
             * 这件事的可见证据 —— 只显示名字的话，用户看不出换没换成功。 */
            snprintf(label, sizeof label, "%s · %s",
                     p->name, p->model[0] ? p->model : S(S0923));

            /* 行本体收窄，把右端让给「×」（见 proj_del_rect 上面的注释） */
            Rect rb = row_rect(i);
            rb.w -= PROJ_DEL_W + PROJ_DEL_GAP;
            w_button(&rb, label,
                     (i == g_sel ? W_BTN_SELECTED : W_BTN_NORMAL)
                     | (i == projects_active() ? W_BTN_PRIMARY : 0)
                     | (app_touch_on(&rb) ? W_BTN_PRESSED : 0));

            /* 「×」删除键。只剩一个任务时画成**禁用态** ——
             * projects_remove() 本来就会拒绝，但"点了没反应"和
             * "看得出不能点"是两回事，后者才不让人反复去试。 */
            Rect rx = proj_del_rect(i);
            /* 「×」= U+00D7，字库里是**全角 16px**（实测 app/data/font.bin），
             * 24px 宽的按钮扣掉 6px 内边距还剩 18px，放得下。
             * 用 ✕(U+2715) 就不行：它只有 6px，画出来又细又小，
             * 在一排 24px 按钮里像是少画了一笔。 */
            w_button(&rx, "×",
                     (projects_count() <= 1 ? W_BTN_DISABLED : W_BTN_NORMAL)
                     | (app_touch_on(&rx) ? W_BTN_PRESSED : 0));
        }

        /* ★ 2026-10-23 真机反馈：「项目根本无法新建」。
         *
         *   查下来功能是有的（Y 键 = 新建），但界面上**一个字都没提** ——
         *   底屏这一屏只有任务列表，空的时候才有一句"按 Y 新建"。
         *   一旦有过任务，那句提示就消失了，新用户完全看不到入口。
         *
         *   所以给它一个**常驻的可点按钮**，而不是靠藏起来的快捷键。
         *   位置放在列表末尾（不是标题栏）：底屏只有 320px 宽，
         *   标题栏右侧已经有页码，再塞按钮会把任务名挤掉。
         *
         *   ⚠️ 任务超过 4 个时列表要滚动，而滚动**还没实现** ——
         *   那时第 5 个及以后会看不见，这个按钮也会落到可见区之外。
         *   这是既有缺陷，不是本次改出来的，已记进 BACKLOG。 */
        {
            Rect r = row_rect(nrow);
            w_button(&r, S(S0922),
                     W_BTN_NORMAL | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
        }

        /* 确认弹窗压在最后画（模态）。 */
        if (g_proj_del >= 0)
            proj_del_popup();
        break;
    }

    case PANEL_FILE: {
        for (int i = 0; i < g_fn && i < ROW_CAP; ++i) {
            char label[72];
            Rect r = row_rect(i);
            snprintf(label, sizeof label, "%s  %uK", g_files[i].name,
                     (g_files[i].size + 1023) / 1024);
            w_button(&r, label,
                     (i == g_sel ? W_BTN_SELECTED : W_BTN_NORMAL)
                     | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
        }
        if (g_fn == 0)
            w_wrap(x, ROW_Y0, w, "这个目录是空的（AI 写出来的文件会出现在这）",
                   w_c(C_SLOT_MUTED), TEXT_LINE_H);
        break;
    }

    default: {
        /* 浏览：画文档行。这里与 sc_viewer.c 是同一种做法，
         * 但不复用它的静态状态 —— 两个屏各有各的滚动位置。
         * ★ 2026-10-28 字号可调：这一格是**阅读区**，按设置放大。
         *   行高与"一屏几行"都必须跟着 text_line_h() 走 ——
         *   只放大字不放大行距，字会叠在一起，而排版护栏看不出来。 */
        const int lh      = text_line_h();
        const int row_cap = (int)((PANEL_BOT - PANEL_Y0) / (float)lh);
        int y = 0;

        r_text_scale_set(app_text_scale());
        for (int i = g_top; i < g_doc.count && y < row_cap; ++i, ++y) {
            const HtmlLine *l = &g_doc.line[i];
            float yy = PANEL_Y0 + (float)y * (float)lh;
            w_line(x, yy, w, l->text,
                   l->kind == HL_H1 || l->kind == HL_H2 || l->kind == HL_H3
                       ? w_c(C_SLOT_ACC_DK) : w_c(C_SLOT_FG));
        }
        if (!g_loaded)
            w_wrap(x, PANEL_Y0, w, "在「文件」里选一个 .html 或 .txt 打开",
                   w_c(C_SLOT_MUTED), lh);
        break;
    }
    }

}

/* ==========================================================================
 * 对话屏第 0 格「选项」——即时可调的四项
 *
 * 用户原话：「把聊天那一页改成选项，加入一些可以及时控制的选项，
 * 包括当时做好的上下文等也放在这里」。
 *
 * 为什么是这四项：它们**直接影响下一次请求**，用户调完立刻想问一句看看效果
 * （比如"答太短了"就调回复长度、"它不记得我刚才说的"就加轮数）。
 * 而主题、语言、OTA 那些调一次就不动的，留在设置屏就好。
 *
 * 为什么不放"助手人设 / 记忆"：那是**长文本**，在 320px 的底屏上
 * 用左右键调不了，得开文本框 —— 那是录入屏/设置屏的活。
 * ========================================================================== */

/* ★ 2026-10-30：4 → 5。第 5 行是「复制代码」—— 一个**命令**行，
 * 不是旋钮（左右键对它无效，只认 A）。加它的原因：3DS 没有系统剪贴板，
 * 而所有按键都被占了，唯一不冲突的位置就是这里。 */
#define OPT_ROWS  5
#define OPT_Y0    46.0f
#define OPT_H     24.0f

static int g_opt_sel;

/* 「复制代码」这一行由宿主屏（对话页）提供实现：
 * 有没有可复制的、复制动作怎么做，dock 不该知道对话的历史。
 * 没注册就整行灰着 —— 别的屏用这个面板时不该看到一个点不动的命令。 */
static bool (*g_copy_has)(void);
static void (*g_copy_run)(void);

void dockui_opt_set_copy(bool (*has)(void), void (*run)(void))
{
    g_copy_has = has;
    g_copy_run = run;
}

/* ★★ 2026-10-25 用户要求：
 *   「保证每个知识点都能连到思考强度开关；确定不了的，选项页那行字变灰、
 *    点不动；所有预设厂商都要明确能否控制。」
 *
 *   判据只有一个来源：provider 表里的 .think（provider_think_capable）。
 *   本文件**不自己维护第二张能力表** —— 两张表迟早有一处漏改，
 *   而漏改的表现是"界面说能调、请求里压根没发"，用户只会觉得开关是坏的。 */
static bool opt_avail(int i)
{
    const AppConfig *c;

    if (i == 4)
        return g_copy_has && g_copy_has();
    if (i != 0)
        return true;

    c = app_cfg();
    return provider_think_capable(provider_find(c ? c->ai.provider : NULL));
}

/* 行首说明为什么这一行点不动（不可用时代替"档位名"）。 */
static const char *opt_why(int i)
{
    const AppConfig *c = app_cfg();
    ProviderThink     k = provider_think_kind(provider_find(c ? c->ai.provider : NULL));

    (void)i;
    if (k == PROVIDER_THINK_UNKNOWN)
        return S(S0980);          /* 未查证（先灰着） */
    return S(S0979);              /* 不可调（该模型没这参数） */
}

/* 下一个**可用**的行。不可用的行直接跳过 ——
 * 能选中却按不动，用户会以为按键坏了。 */
static int opt_step_row(int from, int dir)
{
    int i = from;

    for (int n = 0; n < OPT_ROWS; ++n) {
        i = (i + dir + OPT_ROWS) % OPT_ROWS;
        if (opt_avail(i))
            return i;
    }
    return from;
}

/* 值的中文/英文显示都走 S()，与设置屏同一套编号 —— 两处显示必须一致，
 * 否则用户会以为设置屏改了没生效。 */
static void opt_value(int i, char *out, size_t n)
{
    const AppConfig *c = app_cfg();

    if (!c) { snprintf(out, n, "-"); return; }

    switch (i) {
    case 0:
        /* 不能调的时候，值列写"为什么不能调"，而不是照念档位名 ——
         * 念档位名会让人以为"现在就是这档，只是点不动"，那是另一种误导。 */
        if (!opt_avail(0))
            snprintf(out, n, "%s", opt_why(0));
        else
            snprintf(out, n, "%s", thinking_name(c->ai.thinking));
        break;
    case 1: {
        /* 0 的含义是"用默认"，而默认就是 16 条 —— 直接显示实际生效的条数，
         * 比显示"默认"两个字有用（用户问的是"它记得多少"）。 */
        int t = c->ai.context_turns > 0 ? c->ai.context_turns : 16;
        snprintf(out, n, S(S0864), t);
        break;
    }
        break;
    case 2:
        snprintf(out, n, "%s",
                 c->ai.reply_len == CONFIG_REPLY_SHORT ? S(S0861)
               : c->ai.reply_len == CONFIG_REPLY_LONG  ? S(S0862) : S(S0826));
        break;
    case 4:
        snprintf(out, n, "%s", (g_copy_has && g_copy_has()) ? S(S0987) : S(S0988));
        break;
    default:
        /* ★ 这里原先写的是 S0001 / S0002 —— 而那两个编号真实内容是
         *   「这个键还没有对应实现」和「设置已改，但写不进配置文件」。
         *   也就是说设置屏选"中文"时，值列显示的是"这个键还没有对应实现"。
         *   已改用 S0947（中文）/ 硬编码 English / S0863（跟随界面），
         *   与设置屏保持一致（那边也一起修了）。 */
        if (c->ai.reply_lang == 1)      snprintf(out, n, "%s", S(S0946));
        else if (c->ai.reply_lang == 2) snprintf(out, n, "English");
        else                            snprintf(out, n, "%s", S(S0863));
        break;
    }
}

static void opt_label(int i, char *out, size_t n)
{
    snprintf(out, n, "%s",
             i == 0 ? S(S0382) : i == 1 ? S(S0859)
           : i == 2 ? S(S0858) : i == 4 ? S(S0986) : S(S0860));
}

/* 切一格。**改完立刻 config_save()** —— 这一屏的价值就是"即时生效"，
 * 攒着不存的话，用户退出去发现没变会以为是坏的。 */
static void opt_step(int i, int delta)
{
    AppConfig *c = app_cfg();

    if (!c)
        return;

    /* 卖不了的旋钮不许转：键盘、触摸、自动轮播都可能走到这里，
     * 守卫放在**动作入口**，比在每个调用点判一遍可靠。 */
    if (!opt_avail(i))
        return;

    /* 第 5 行是**命令**不是旋钮：左右键对它没有意义。
     * 不早退的话会掉进 default，去改别的设置 —— 那种"按左键把语言改了"
     * 的 bug 在屏上完全看不出来。 */
    if (i == 4)
        return;

    switch (i) {
    case 0:
        c->ai.thinking = (c->ai.thinking + delta + 4) % 4;
        app_status_set(S(S0900), thinking_name(c->ai.thinking));
        break;
    case 1: {
        /* 8 -> 16 -> 24 -> 48 -> 8，和设置屏同一串档位（2026-12-09 起）
         * ★ 去掉原来的 0（"默认"）档：默认值已经改成 16，还留一个 0 只会让
         *   循环里两项看起来一样。4 档是"用户想少带/多带"能感知到的最小集合。 */
        static const int kTurn[] = { 8, 16, 24, 48 };
        int k = 0;
        for (int j = 0; j < 4; ++j)
            if (kTurn[j] == c->ai.context_turns) { k = j; break; }
        k = (k + (delta > 0 ? 1 : 3)) % 4;
        c->ai.context_turns = kTurn[k];
        app_status_set(S(S0859));
        break;
    }
    case 2:
        c->ai.reply_len = (c->ai.reply_len + delta + 3) % 3;
        app_status_set(S(S0858));
        break;
    default:
        c->ai.reply_lang = (c->ai.reply_lang + delta + 3) % 3;
        app_status_set(S(S0860));
        break;
    }
    /* 用 app 层的封装：先标脏再立刻落盘。
     * config_save(cfg) 只在"我手里有一份完整副本"时才该直接调，
     * 这里改的是全局 app_cfg()，走 dirty + save_now 才不会漏掉
     * 别的模块挂在同一份配置上的改动。 */
    app_cfg_dirty();
    app_cfg_save_now();
}

void dockui_render_opt(void)
{
    const float x = (float)W_BOT_MARGIN;
    const float w = (float)W_BOT_USABLE;

    /* ★ 光标可能停在一行"不可用"上（默认就是第 0 行，而它可能灰着）。
     *   不纠正的话，整屏**没有任何行高亮** —— 用户不知道光标在哪、
     *   也不知道左右键会改哪一项。这里每帧纠一次，代价可以忽略。 */
    if (!opt_avail(g_opt_sel))
        g_opt_sel = opt_step_row(g_opt_sel, +1);

    for (int i = 0; i < OPT_ROWS; ++i) {
        char lab[40], val[40], line[96];
        Rect r;
        r.x = x;
        r.y = OPT_Y0 + (float)i * (OPT_H + 2.0f);
        r.w = w;
        r.h = OPT_H;

        opt_label(i, lab, sizeof lab);
        opt_value(i, val, sizeof val);
        /* 一行放不下"标签 ……… 值"：值和标签分别画，值右对齐 */
        snprintf(line, sizeof line, "%s", lab);
        {
            const bool on = opt_avail(i);
            /* 不可用的行：不画选中底色（那个底色等于告诉用户"这行能操作"）。 */
            r_rect(&(Rect){ 0, r.y - 2, R_BOT_W, OPT_H - 2, 0 },
                   (on && i == g_opt_sel) ? w_c(C_SLOT_ACC_LT) : w_c(C_SLOT_BG));
            r_text(&(Rect){ x + 8, r.y + 3, w - 100, 16, 0 }, line,
                   !on ? w_c(C_SLOT_FAINT)
                       : (i == g_opt_sel ? w_c(C_SLOT_ACC_DK) : w_c(C_SLOT_FG)));
        }

        {
            int vw = text_width(val);
            r_text(&(Rect){ (float)(W_BOT_MARGIN + W_BOT_USABLE - vw), r.y + 3,
                            (float)(vw + 2), 16, 0 }, val,
                   !opt_avail(i) ? w_c(C_SLOT_FAINT) : w_c(C_SLOT_ACC_DK));
        }
    }

    /* ★ 这里原先另有一行「点一行即切换，立刻生效」（S0947），
     *   2026-10-23 删掉：页脚现在给了操作指引，两者说的都是"这一格怎么用"，
     *   两行叠在 320×240 的下屏上就是同一件事讲两遍，而内容区只剩
     *   168..205 这三十来像素 —— 留着它，第四行选项会被压到页脚边上。 */

    /* ★ 最下行操作指引（2026-10-23 用户要求）：十字键上下选行、左右切值。
     *   这一格的页脚原先没有内容，指引就写在这里。
     *   与对话框不同，这里**不轮播** —— 这一格只有四个键位要讲，
     *   一行放得下（实测 271px < 300），轮播只会让它闪。 */
    w_bot_footer(S(S0963));
}

bool dockui_touch_opt(int tx, int ty)
{
    for (int i = 0; i < OPT_ROWS; ++i) {
        Rect r;
        r.x = (float)W_BOT_MARGIN;
        r.y = OPT_Y0 + (float)i * (OPT_H + 2.0f);
        r.w = (float)W_BOT_USABLE;
        r.h = OPT_H;
        if (w_hit(&r, tx, ty)) {
            if (!opt_avail(i))
                return true;        /* 点得中、但不给切：灰着就是答案 */
            g_opt_sel = i;
            /* 第 5 行是**命令**：点一下就执行，不是"换下一档"。
             * 只切档不执行的话，触摸用户点完什么也没发生 ——
             * 而屏幕上写着"按 A 复制"，他既不知道 A 在哪，也看不到结果。 */
            if (i == 4) {
                if (g_copy_run)
                    g_copy_run();
                return true;
            }
            opt_step(i, +1);        /* 点一下 = 换下一档，和设置屏一致 */
            return true;
        }
    }
    return false;
}

void dockui_keys_opt(u32 down)
{
    if (down & KEY_UP)   { g_opt_sel = opt_step_row(g_opt_sel, -1); return; }
    if (down & KEY_DOWN) { g_opt_sel = opt_step_row(g_opt_sel, +1); return; }
    /* 第 5 行是命令：A = 执行，左右键什么都不做（opt_step 里已经早退）。 */
    if (down & KEY_A) {
        if (g_opt_sel == 4) {
            if (g_copy_run && opt_avail(4))
                g_copy_run();
            return;
        }
        opt_step(g_opt_sel, +1);
        return;
    }
    if (down & KEY_RIGHT)           { opt_step(g_opt_sel, +1); return; }
    if (down & KEY_LEFT)            { opt_step(g_opt_sel, -1); return; }
}

/* 画滑轨条本身。宿主屏自己也能画（它有 5 格而不是 4 格）。 */
static void render_rail(void)
{
    for (int i = 0; i < PANEL_N; ++i) {
        Rect r = rail_rect(i);
        w_button(&r, panel_name(i),
                 (i == g_panel ? W_BTN_SELECTED : W_BTN_NORMAL)
                 | (app_touch_on(&r) ? W_BTN_PRESSED : 0));
    }

    w_center((float)R_BOT_W / 2.0f, 202.0f,
             "← → 切格   A 执行   B 返回", w_c(C_SLOT_FAINT));
}

static void render_bottom(void)
{
    /* 拼音键盘展开时整屏让给它 —— 候选、字母、动作都在里面。 */
    if (g_ime) {
        dockui_render_ime();
        return;
    }
    dockui_render(g_panel);
    render_rail();
}

/* ------------------------------------------------------------------ 行为 */

static void dock_enter(void)
{
    AppConfig *c = app_cfg();

    projects_load(c ? c->ai.provider : NULL, c ? c->ai.model : NULL);
    scan_files();
    g_panel = PANEL_KEY;
    g_sel = 0;
    /* 只在**没被宿主绑走**时清自己的缓冲：绑走之后 g_text 是对话的输入框，
     * 在这一屏 enter 时清它，就等于用户切一下格子就把刚打的字擦了。 */
    if (!g_txt_dst)
        g_text[0] = '\0';
    app_note("dock: enter (%d projects, %d files)",
             projects_count(), g_fn);
}

/* 键盘面板的三个按钮 */
static void key_edit(void)
{
    char buf[DOCK_TEXT_MAX];
    snprintf(buf, sizeof buf, "%s", txt());
    /* 字符数上限按 3 字节/字保守换算，避免中文把缓冲写穿
     * （同 sc_chat.c 的 open_keyboard 那条规矩）。 */
    if (ui_input_text("输入文字", buf, (int)(txt_cap() - 1) / 3,
                      txt(), txt_cap()))
        app_status_set("已输入 %d 字节", (int)strlen(txt()));
}

/* 送到对话。
 *
 * ★ 2026-10-24：这里原来是**占位实现** —— 只写一句"文字已备好，
 *   按 A 进对话继续"，因为那时本模块的 g_text 与对话屏的 g_input
 *   是两个互不相识的缓冲，"送"不过去。
 *
 *   现在宿主把文本绑了进来（见 dockui_bind_text），这里就只登记
 *   "有一次发送请求"，由对话屏在同一帧取走并真的发出去。
 *   为什么不在这里直接发：发送要用对话屏的 g_pending / 占位消息 /
 *   错误分支那一整套，把网线拉进本模块会让面板也依赖 chatapi。 */
static void key_send(void)
{
    if (!txt()[0]) {
        app_status_set("还没有输入内容");
        return;
    }
    g_send_req = true;
    app_note("dock: key_send len=%d", (int)strlen(txt()));
}

bool dockui_take_send(void)
{
    if (!g_send_req)
        return false;
    g_send_req = false;
    return true;
}

bool dockui_touch(int panel, int tx, int ty)
{
    switch (panel) {
    case PANEL_KEY:
        if (w_hit(&(Rect){ 10.0f,  126.0f, 146.0f, 36.0f, 0 }, tx, ty)) {
            ime_reset();
            g_cpage = 0;
            g_ime = true;
            app_status_set("拼音：打字母，选候选");
            return true;
        }
        if (w_hit(&(Rect){ 164.0f, 126.0f, 146.0f, 36.0f, 0 }, tx, ty)) {
            key_edit();
            return true;
        }
        if (w_hit(&(Rect){ 10.0f,  168.0f, 146.0f, 36.0f, 0 }, tx, ty)) {
            txt()[0] = '\0';
            app_status_set("已清空");
            return true;
        }
        if (w_hit(&(Rect){ 164.0f, 168.0f, 146.0f, 36.0f, 0 }, tx, ty)) {
            key_send();
            return true;
        }
        break;

    case PANEL_PROJ:
        /* 弹窗开着 → 整屏只认那两个按钮。点别处等于"取消"（不是"删除"）：
         * 误触的默认结果必须是「什么都没发生」。 */
        if (g_proj_del >= 0) {
            if (w_hit(&PROJ_DEL_BTN_YES, tx, ty)) {
                int i = g_proj_del;

                g_proj_del = -1;
                proj_remove(i);
            } else if (w_hit(&PROJ_DEL_BTN_NO, tx, ty)) {
                g_proj_del = -1;
                app_status_set(S(S0983));
            }
            return true;
        }

        for (int i = 0; i < projects_count() && i < proj_new_row(); ++i) {
            /* ★ 先判「×」，后判整行（2026-10-24）。
             *   叉的矩形整个落在行矩形里面 —— 顺序反了的话，
             *   点叉会被当成"切到这一行"，删除按钮形同不存在，
             *   而且用户会以为"我明明点了叉，怎么只是切过去了"。 */
            Rect rx = proj_del_rect(i);
            if (w_hit(&rx, tx, ty)) {
                /* 不再当场删：先弹确认（见 g_proj_del 的注释）。 */
                if (projects_count() > 1) {
                    g_proj_del = i;
                    app_note("dock: ask delete #%d", i);
                } else {
                    proj_remove(i);      /* 只剩一个时由 proj_remove 自己拒绝并提示 */
                }
                return true;
            }
            Rect r = row_rect(i);
            if (w_hit(&r, tx, ty)) {
                g_sel = i;
                apply_project(i);
                return true;
            }
        }
        /* 「+ 新建任务」按钮（行号与渲染共用 proj_new_row，别各算各的）。
         * ⚠️ 必须先落成局部变量再取地址 —— row_rect() 返回的是**值**，
         *   `&row_rect(...)` 编译不过（error: lvalue required as unary '&'）。 */
        {
            Rect rn = row_rect(proj_new_row());
            if (w_hit(&rn, tx, ty)) {
                new_task();
                return true;
            }
        }
        break;

    case PANEL_FILE:
        for (int i = 0; i < g_fn && i < ROW_CAP; ++i) {
            Rect r = row_rect(i);
            if (w_hit(&r, tx, ty)) {
                g_sel = i;
                open_doc(g_files[i].name);
                return true;
            }
        }
        break;

    default:
        break;
    }
    return false;   /* 没命中：宿主可以继续处理（比如点到了别的键） */
}

static void dock_handle(u32 down, u32 held)
{
    (void)held;

    if (g_ime) {
        int tx, ty;
        if (app_touch_down(&tx, &ty))
            dockui_ime_touch(tx, ty);
        else
            dockui_ime_keys(down);
        return;
    }

    /* ---- 滑轨：触摸优先，然后是左右键 ---- */
    {
        int tx, ty;
        if (app_touch_down(&tx, &ty)) {
            for (int i = 0; i < PANEL_N; ++i) {
                Rect r = rail_rect(i);
                if (w_hit(&r, tx, ty)) {
                    g_panel = i;
                    g_sel = 0;
                    if (i == PANEL_FILE)
                        scan_files();
                    app_note("dock: rail -> %d", i);
                    return;
                }
            }
            dockui_touch(g_panel, tx, ty);
            return;
        }
    }

    if (down & (KEY_LEFT | KEY_L)) {
        g_panel = (g_panel + PANEL_N - 1) % PANEL_N;
        g_sel = 0;
        if (g_panel == PANEL_FILE) scan_files();
        return;
    }
    if (down & (KEY_RIGHT | KEY_R)) {
        g_panel = (g_panel + 1) % PANEL_N;
        g_sel = 0;
        if (g_panel == PANEL_FILE) scan_files();
        return;
    }

    if (down & KEY_B) {
        if (g_panel == PANEL_BROWSE) {
            g_panel = PANEL_FILE;        /* 浏览里 B 只退一层 */
            g_sel = 0;
            return;
        }
        app_pop();
        return;
    }

    dockui_keys(g_panel, down);
}

bool dockui_wants_lr(void)
{
    /* g_pick >= 0 = "刚建完任务，正在给挑模型"这个模态子状态。
     * 只有它在用 ←/→；其余面板一律把左右让给宿主的切格。 */
    return g_panel == PANEL_PROJ && g_pick >= 0;
}

bool dockui_wants_select(void)
{
    /* 只有项目格：SELECT = 删掉当前任务（见 dockui_keys 的 PANEL_PROJ）。 */
    return g_panel == PANEL_PROJ;
}

void dockui_keys(int panel, u32 down)
{
    (void)panel;
    switch (panel) {
    case PANEL_KEY:
        if (down & KEY_A) key_edit();
        else if (down & KEY_X) { txt()[0] = '\0'; app_status_set("已清空"); }
        else if (down & KEY_Y) key_send();
        break;

    case PANEL_PROJ: {
        int n = projects_count();

        /* ★ "刚建完，正在挑模型"状态：这一小段**接管全部按键**，
         *   免得用户在挑的时候误按 A 又把任务重开一遍。
         *   ←/→ 换一家的下一把、A 敲定、B 保持默认、其余键忽略。 */
        if (g_pick >= 0) {
            if (down & KEY_LEFT)  { cycle_task_api(g_pick, -1); announce_pick(); }
            else if (down & KEY_RIGHT) { cycle_task_api(g_pick, +1); announce_pick(); }
            else if (down & KEY_A)     { g_pick = -1; app_status_set(S(S0936)); }
            else if (down & KEY_B)     { g_pick = -1; app_status_set(S(S0937)); }
            return;
        }

        /* 删除确认弹窗（模态，优先于一切）。
         * A / B / ← = 取消（安全侧）；→ 或 Y = 删除 ——
         * 删除需要一次**方向明确**的动作，不能靠"顺手按了 A"。 */
        if (g_proj_del >= 0) {
            if (down & (KEY_A | KEY_B | KEY_LEFT)) {
                g_proj_del = -1;
                app_status_set(S(S0983));
            } else if (down & (KEY_RIGHT | KEY_Y)) {
                int i = g_proj_del;

                g_proj_del = -1;
                proj_remove(i);
            }
            return;
        }

        if (down & KEY_UP)   { g_sel = (g_sel > 0) ? g_sel - 1 : n - 1; return; }
        if (down & KEY_DOWN) { g_sel = (g_sel + 1 < n) ? g_sel + 1 : 0; return; }

        if (down & KEY_A) { apply_project(g_sel); return; }

        /* ★ X = 换这个任务的模型，取值来源是**已添加的 API**（有 Key 的条目）。
         *   左肩键回退、X 前进 —— 两条方向都留着，免得只能单向转圈。 */
        if (down & KEY_X)     { cycle_task_api(g_sel, +1); return; }
        if (down & KEY_L)     { cycle_task_api(g_sel, -1); return; }

        /* ★ Y = 新建任务（先起名，再按 X 换模型） */
        if (down & KEY_Y) { new_task(); return; }

        /* ★ START = 改当前任务的名字 */
        if (down & KEY_START) { rename_task(g_sel); return; }

        if (down & KEY_SELECT) {
            /* 与「×」一致：先确认。只剩一个任务时直接交给 proj_remove 去拒绝。 */
            if (projects_count() > 1) {
                g_proj_del = g_sel;
                app_note("dock: ask delete #%d (SELECT)", g_sel);
            } else {
                proj_remove(g_sel);
            }
            return;
        }
        break;
    }

    case PANEL_FILE:
        /* 清空回收站：SELECT 两步。见 g_purge_armed 的注释。
         * 文案刻意短（状态行只有 384px）：S0017/S0018 那种整句
         * 放进来会直接撑爆版面，护栏会报 "467px > 384px"。 */
        if (down && !(down & KEY_SELECT))
            g_purge_armed = false;       /* 按了别的键 = 放弃这次清空 */
        if (down & KEY_SELECT) {
            char msg[192];

            if (!g_purge_armed) {
                g_purge_armed = true;
                app_status_set("再按 SELECT 永久清空回收站");
            } else {
                g_purge_armed = false;
                actfile_trash_purge(msg, sizeof msg);
                /* 不直接显示 msg：那是给对话流看的整句，
                 * 状态行放不下。这里只报个数。 */
                app_status_set("已清空回收站");
            }
            return;
        }
        if (down & KEY_Y) { scan_files(); app_status_set("已刷新：%d 个文件", g_fn); return; }
        if (g_fn == 0) return;
        if (down & KEY_UP)   { g_sel = (g_sel > 0) ? g_sel - 1 : g_fn - 1; return; }
        if (down & KEY_DOWN) { g_sel = (g_sel + 1 < g_fn) ? g_sel + 1 : 0; return; }
        if (down & KEY_A) { open_doc(g_files[g_sel].name); return; }
        if (down & KEY_X) { trash_file(g_files[g_sel].name); return; }
        break;

    case PANEL_BROWSE:
        if (down & KEY_UP)   { if (g_top > 0) --g_top; return; }
        if (down & KEY_DOWN) { if (g_top + 1 < g_doc.count) ++g_top; return; }
        if (down & KEY_A)    { g_panel = PANEL_BROWSE; return; }
        break;

    default:
        break;
    }
}

/* ---------------- 组件 API（宿主屏用） ---------------- */

void dockui_init(void)
{
    AppConfig *c = app_cfg();
    projects_load(c ? c->ai.provider : NULL, c ? c->ai.model : NULL);
    scan_files();
}

const char *dockui_name(int panel)
{
    return panel_name(panel);
}

bool dockui_ime_active(void)
{
    return g_ime;
}

/* ★ 给宿主屏用的开/关。对话页的「键盘」按钮走这里，不再开系统 swkbd
 *   —— 3DS 的系统键盘**没有中文拼音页**（SWKBD_TYPE_WESTERN 还会在日版
 *   机器上关掉假名输入），所以中文只能靠我们自己的 ime 引擎。
 *   宿主屏想收自己的缓冲时，先 ime_bind() 再 open。 */
void dockui_ime_open(void)
{
    ime_reset();
    g_cpage = 0;
    g_ime = true;
    g_ime_sendable = false;     /* 由宿主自己显式打开（见 allow_send） */
    /* 上一次会话可能留了一个没被取走的"发送"登记。
     * 不清的话，这次刚打开键盘就会自己发一条 —— 而且那条是上一轮的文字。 */
    g_send_req = false;
}

void dockui_ime_close(void)
{
    g_ime = false;
    g_ime_sendable = false;
    g_send_req = false;
    /* 清掉"刚刚按过哪一格"：留着的话下次打开键盘会先闪一下，
     * 看起来像自己按到了什么。 */
    g_ime_hit_id = -1;
}

void dockui_rail_rect(int i, float *x, float *y, float *w, float *h)
{
    Rect r = rail_rect(i);
    if (x) *x = r.x;
    if (y) *y = r.y;
    if (w) *w = r.w;
    if (h) *h = r.h;
}

const Screen g_screen_dock = {
    .id            = SCREEN_DOCK,
    .name          = "SCREEN_DOCK",
    .enter         = dock_enter,
    .leave         = NULL,
    .render_top    = render_top,
    .render_bottom = render_bottom,
    .handle        = dock_handle,
};
