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
#include <time.h>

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
#include "doubao.h"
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
/* ★ 2026-12-18：自动打开 AI 做出来的 HTML 要用的状态。
 *   docpath —— 完整路径（file.write 在 L4/L5 允许写 out/ 之外的绝对路径）
 *   docsize —— 载入时那份文件的字节数（sdmc 没有 mtime：文件被重写、大小变了
 *              就重读；大小没变就不动，保住滚动位置）
 *   docpin  —— 这份是用户从「文件」里亲手点的：有**新写出来的** HTML 之前不抢它
 *   pinrec  —— 点开那份时 actions_last_html() 的快照（判断"有没有新 HTML"） */
static char    g_docpath[192];
static long    g_docsize = -1;
static bool    g_docpin;
static char    g_pinrec[192];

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

/* 载入一份文档到「浏览」。pin=true：用户在「文件」里亲手点的
 * （有**新写出来的** HTML 之前，进「浏览」格不会把它换掉 —— 见 dockui_browse_latest）。 */
static bool browse_load(const char *path, const char *name, bool pin)
{
    struct stat st;

    g_loaded = html_parse_file(path, &g_doc);
    g_top = 0;
    snprintf(g_docname, sizeof g_docname, "%s", name);
    snprintf(g_docpath, sizeof g_docpath, "%s", path);
    g_docsize = (stat(path, &st) == 0) ? (long)st.st_size : -1;

    if (g_loaded && g_doc.count > 0) {
        const char *rec;

        g_panel  = PANEL_BROWSE;
        g_sel    = 0;
        g_docpin = pin;
        if (pin) {
            rec = actions_last_html();
            snprintf(g_pinrec, sizeof g_pinrec, "%s", rec ? rec : "");
        }
        app_status_set("%s · %d 行", g_docname, g_doc.count);
        return true;
    }
    app_status_set("打不开 %s（不是文本 / 空文件）", name);
    return false;
}

static void open_doc(const char *name)
{
    char path[192];

    snprintf(path, sizeof path, "%s/%s", actions_dir(), name);
    browse_load(path, name, true);
}

/* 后缀是不是 .html / .htm（大小写不敏感；结尾匹配，不认 "a.html.bak"）。 */
static bool html_suffix(const char *n)
{
    static const char *const EXT[2] = { ".html", ".htm" };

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

/* 代码围栏落盘的文件名 codeNNN.ext 里的序号：越大越新。不是这种名字返回 -1。 */
static int code_num(const char *n)
{
    int v = 0;

    if (strncmp(n, "code", 4) != 0)
        return -1;
    n += 4;
    if (*n < '0' || *n > '9')
        return -1;
    while (*n >= '0' && *n <= '9') {
        v = v * 10 + (*n - '0');
        if (v > 99999)
            return -1;
        ++n;
    }
    return v;
}

/* 找"最新的一份 HTML"：
 *   ① actions_last_html() —— AI 最近一次写出去的 HTML（file.write 成功 /
 *      代码围栏落盘时记的；持久化在 out/.last_html，重启还在）。这份可能是
 *      out/ 之外的绝对路径（L4/L5 放行），目录扫描看不到，所以先认它；
 *   ② 没有记录（文件是从电脑拷进来的、或者记录被删了）才扫 out/：
 *      codeNNN.html 取编号最大的；其余名字按字典序兜底。
 *
 * ⚠️ 为什么不用 mtime 排新旧：3DS 的 sdmc 不提供文件修改时间（devkitARM 的
 *    stat 里 st_mtime 恒为 0 —— 模拟器实测过），比 mtime 只会恒等。 */
static bool newest_html(char *path, size_t pathcap, char *name, size_t namecap,
                        struct stat *st_out)
{
    const char    *rec = actions_last_html();
    const char    *base = actions_dir();
    DIR           *d;
    struct dirent *e;
    bool           found = false;
    int            best_rank = -1;

    if (rec && html_suffix(rec)) {
        struct stat st;

        if (stat(rec, &st) == 0 && !S_ISDIR(st.st_mode)) {
            const char *slash = strrchr(rec, '/');

            snprintf(path, pathcap, "%.*s", (int)(pathcap - 1), rec);
            snprintf(name, namecap, "%.*s", (int)(namecap - 1),
                     slash ? slash + 1 : rec);
            if (st_out)
                *st_out = st;
            return true;
        }
    }

    d = opendir(base);
    if (!d)
        return false;

    while ((e = readdir(d)) != NULL) {
        char        full[192];
        struct stat st;
        int         rank;

        if (!html_suffix(e->d_name))
            continue;
        {
            size_t bl = strlen(base), nl = strlen(e->d_name);

            if (bl + 1 + nl + 1 > sizeof full)
                continue;                /* 名字长到装不下：跳过，不截成另一个路径 */
            memcpy(full, base, bl);
            full[bl] = '/';
            memcpy(full + bl + 1, e->d_name, nl + 1);
        }
        if (stat(full, &st) != 0 || S_ISDIR(st.st_mode))
            continue;

        rank = code_num(e->d_name);
        if (!found || rank > best_rank ||
            (rank == best_rank && rank < 0 &&
             strcmp(e->d_name, name) > 0)) {
            found = true;
            best_rank = rank;
            snprintf(path, pathcap, "%.*s", (int)(pathcap - 1), full);
            snprintf(name, namecap, "%.*s", (int)(namecap - 1), e->d_name);
            if (st_out)
                *st_out = st;
        }
    }
    closedir(d);
    return found;
}

/* ★ 2026-12-20：打开指定的一份文档（对话页「运行」按钮用）。
 *   和从「文件」点开同一个语义（pin=true）：之后没有新 HTML 写出来之前，
 *   切走再切回「浏览」不会被换回最新那份。 */
void dockui_browse_open(const char *path, const char *name)
{
    char nm[64];

    if (!path || !path[0])
        return;
    if (!name || !name[0]) {
        const char *slash = strrchr(path, '/');

        snprintf(nm, sizeof nm, "%.*s", (int)(sizeof nm - 1),
                 slash ? slash + 1 : path);
        name = nm;
    }
    g_panel = PANEL_BROWSE;
    g_sel = 0;
    if (browse_load(path, name, true))
        app_note("dock: browse open %s", name);
}

/* ★★ 2026-12-18 用户要求：「如果它给我做出 HTML 文件……可以直接在
 *    那一行底下的『浏览』里打开，直接就能看到它做出来一个小网页」。
 *
 *    以前「浏览」只是「文件」格的阅读器：没在「文件」里按过 A，进来就
 *    只有一句提示。现在**切进「浏览」格时**（宿主每次切格都会调这里）
 *    自动打开 AI 最近写出来的 HTML —— 不必先经过「文件」格。
 *
 *    不抢的两条：
 *      · 用户从「文件」亲手点开的文档（pin）：只要点开之后没有**新**的
 *        HTML 写出来（actions_last_html() 的记录没变），就不抢它；
 *      · 当前显示的就是这一份、大小也没变：不重读（保住滚动位置）。 */
void dockui_browse_latest(void)
{
    char        path[192], name[64];
    struct stat st;
    struct stat *stp = &st;

    if (!newest_html(path, sizeof path, name, sizeof name, stp))
        return;                      /* 一份 HTML 都没有：保持现状（空则显示提示） */

    if (g_docpin) {
        const char *rec = actions_last_html();

        if (!rec)
            rec = "";
        if (strcmp(rec, g_pinrec) == 0)
            return;                  /* 亲手点的那份，之后没有新 HTML */
        /* 有新的 HTML 写出来了：pin 让位，落下去打开它 */
    }

    if (g_docpath[0] && strcmp(g_docpath, path) == 0 &&
        stp->st_size >= 0 && (long)stp->st_size == g_docsize)
        return;                      /* 同一份、大小没变：别把滚动位置重置了 */

    if (browse_load(path, name, false))
        app_note("dock: browse auto %s (%d lines)", name, g_doc.count);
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

/* 豆包走扫码 Cookie 登录态、不在 keystore 里，凭据判据与服务目录 prov_ready() 一致。 */
static bool doubao_ready(void)
{
    return db_load_cookie() && db_has_cookie();
}

/* 豆包不在 keystore，用一条固定的合成 KeyEntry 表达（name 仅作日志/显示标签） */
static const KeyEntry g_doubao_entry = {
    "豆包(登录)", "doubao", "doubao", ""
};

/* 可用条目 = keystore 里有 Key 的条目 + 已登录的豆包。
 * 2026-12-27 起与 SCREEN_PICKAPI 共用这一份（dockui_api_ready_*），
 * 不再各写一份导致"那边选得到、这边说没配"。 */
int dockui_api_ready_count(void)
{
    int n = 0;
    for (int i = 0; i < keystore_count(); ++i) {
        const KeyEntry *e = keystore_at(i);
        if (e && e->key[0])
            ++n;
    }
    if (doubao_ready())
        ++n;
    return n;
}

const KeyEntry *dockui_api_ready_at(int k)
{
    for (int i = 0; i < keystore_count(); ++i) {
        const KeyEntry *e = keystore_at(i);
        if (e && e->key[0]) {
            if (k == 0)
                return e;
            --k;
        }
    }
    if (k == 0 && doubao_ready())
        return &g_doubao_entry;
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
    if (provider_find(e->provider)->fmt == PROVIDER_FMT_DOUBAO)
        keystore_clear_active();   /* 豆包无 Key 条目：清掉别家激活，免得盖掉项目选择 */
    else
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
    int n = dockui_api_ready_count();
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
        const KeyEntry *e = dockui_api_ready_at(k);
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
    task_set_api(proj_idx, dockui_api_ready_at(cur));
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
    const KeyEntry *e = dockui_api_ready_at(k);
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
static bool   g_task_naming; /* 当前字段编辑是「新建任务起名」 */
static char g_newtask_buf[PROJ_NAME_MAX + 1];

static void new_task(void)
{
    if (projects_count() >= PROJ_MAX) {
        app_status_set("最多 %d 个任务，先删一个", PROJ_MAX);
        return;
    }

    /* ★ 2026-12-27：起名改用应用内自绘键盘（与 Key/模型编辑同一套），
     *   不再弹系统 swkbd 打断节奏；模拟器里也能自动化走完整「新建→选 API」。 */
    snprintf(g_newtask_buf, sizeof g_newtask_buf, "任务%d", projects_count() + 1);
    g_task_naming = true;
    if (!dockui_edit_open(g_newtask_buf, sizeof g_newtask_buf, "新任务名字")) {
        g_task_naming = false;
        app_status_set("编辑器打开失败");
        return;
    }
    app_note("dock: new task naming open");
}

bool dockui_task_naming_active(void)
{
    return g_task_naming && dockui_edit_active();
}

void dockui_task_naming_finish(bool apply)
{
    AppConfig *c = app_cfg();
    char name[PROJ_NAME_MAX + 1];
    int  i;

    if (!g_task_naming)
        return;
    snprintf(name, sizeof name, "%s", g_newtask_buf);
    g_task_naming = false;
    dockui_edit_close();

    if (!apply) {
        app_status_set("已取消");
        app_note("dock: new task naming cancel");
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
    if (dockui_api_ready_count() > 0) {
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

    w_top_header(panel_name(g_panel), NULL);   /* 2026-12-27：顶屏 400 宽，不能用 w_bot_header */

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

/* ---- 键盘几何（2026-12-26 改版：顶部常显内容框 + 底栏切换/大发送）---------
 *   内容框    y   2 .. 38   （两行文字 + 光标；点框内移动光标；一直显示）
 *   候选行    y  40 .. 62   （5 个 + 右端页码）
 *   字母 4 行 y  64 / 94 / 124 / 154  （与旧版一致，键位手感不变）
 *   底栏      y 184 .. 238  [输入法切换][空格][退格][上屏] + 右侧「发送」大键
 * 旧版的"尾部回显 + 提示行"都撤了：字打上屏之后根本看不全，提示行也挤不下。
 */
#define IME_BOX_X    8.0f
#define IME_BOX_Y    2.0f
#define IME_BOX_W  304.0f
#define IME_BOX_H   36.0f
#define IME_BOX_TX  14.0f               /* 框内文字起点 */
#define IME_BOX_TW 292.0f               /* 框内可用宽 */
#define IME_BOX_L0   3.0f               /* 第一行 y */
#define IME_BOX_L1  20.0f               /* 第二行 y */
#define IME_CAND_Y  40.0f
#define IME_CAND_H  22.0f
#define IME_CAND_W  48.0f
#define IME_CAND_N   5                  /* 一屏 5 个，右侧留给页码 */
#define IME_CAND_X0 10.0f
#define IME_PAGE_X 258.0f
#define IME_PAGE_Y  42.0f

#define IME_KEY_W   28.0f
#define IME_KEY_GAP  2.0f
#define IME_KEY_H   26.0f
#define IME_ROW_Y0  64.0f
#define IME_ROW_DY  30.0f
#define IME_ROW_N    4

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
    r.x = IME_CAND_X0 + (float)i * (IME_CAND_W + IME_KEY_GAP);
    r.y = IME_CAND_Y;
    r.w = IME_CAND_W;
    r.h = IME_CAND_H;
    return r;
}

/* 底栏 5 格：
 *   0 输入法切换（中文输入 ↔ 英文输入 → 系统键盘；宽度够写四个字）
 *   1 空格  2 退格  3 上屏
 *   4 「发送」—— 底栏里唯一加高到 54px、占满右下角的大键。
 *     !g_ime_sendable（改字段的键盘）时它是「收起」。 */
static Rect ime_act_rect(int i)
{
    /* ★ 2026-12-27 用户改版：删掉「上屏」（废弃入口），把省下的宽度给「空格」。
     * 现在四格：0 输入法三态切换(86)  1 大空格(106)  2 删除(44)  3 发送/收起(52，加高) */
    static const float xs[4] = { 10.0f, 100.0f, 210.0f, 258.0f };
    static const float ws[4] = { 86.0f, 106.0f,  44.0f,  52.0f };
    Rect r;
    if (i > 3) i = 3;
    r.x = xs[i];
    r.w = ws[i];
    if (i == 3) { r.y = 184.0f; r.h = 54.0f; }
    else        { r.y = 192.0f; r.h = 34.0f; }
    return r;
}

/* 符号页开关（"123"/"abc"）：放在第三排字母左边的空位（x 10..52）。
 * 原来它是底栏第 0 格；改版后那一格让给了「输入法切换」。 */
static Rect ime_sym_rect(void)
{
    return (Rect){ 10.0f, 124.0f, 42.0f, 26.0f, 0 };
}

/* ★★ 2026-12-27：实体键「键盘焦点」模型 —— 修用户报的"打字极其不灵敏"。
 *
 *   用户原话：「打字，就是那个输入法，反应极其不灵敏。」
 *
 *   查下来**不是触摸丢字**（IM2 趟实测：连点 10 次字母键，10 次全处理、
 *   输入框字节 1→10 严格递增）。真正的问题是**十字键/A/Y 根本打不了字**：
 *     · 十字键被绑成"移动文本光标"（只动光标，不产生任何字母）；
 *     · A 键只在中文模式上屏首选候选，**英文模式按 A 什么都不做**；
 *     · Y 键在对话页 = **直接发送**（于是用户按十字键想选字母、按 A 没反应、
 *       按 Y 结果把半句话发出去了 —— 在操作上这就是"失灵"）。
 *
 *   3DS 用户的肌肉记忆是系统键盘那套：**十字键在键位网格上选键、A 确认**。
 *   现在照这个做：
 *     · 焦点是一个 `(kr, kc)` 网格坐标：
 *         kr = -1 → 候选行（仅当有候选时存在），kc = 0..4 第几个候选；
 *         kr = 0..3 → 字母/符号/数字四行；第 2 行多出的第 0 列是「123/abc」符号页键
 *                     （kc=0 指向它，kc=1.. 才是该行第 0.. 个字母）；
 *         kr = 4 → 底栏五个动作键（输入法切换/空格/删除/上屏/发送），kc = 0..4。
 *     · A 键 = **直接调用 dockui_ime_touch(该键中心的坐标)** ——
 *       不另写一套"按位置执行"的分支，而是复用触摸那条唯一实现。
 *       这样实体键和手指点出来的行为**结构性相同**，不可能走偏
 *       （以后改输入逻辑只改 touch 一处，两边一起变）。
 *
 *   文本光标（g_cur）不再由十字键控制 —— 需要改中间的字时**点内容框**
 *   （`ime_cursor_from_tap` 原样保留，IE 趟正是用触摸点的，所以不受影响）。
 */
static int g_kr = 0;    /* 默认停在第一排第一个字母上 */
static int g_kc = 0;

#define IME_KR_CAND  (-1)
#define IME_KR_ACT    4

static int ime_kcol_count(int kr)
{
    if (kr == IME_KR_CAND) {
        int n = ime_cand_count();
        int left = n - g_cpage * IME_CAND_N;
        if (left < 0) left = 0;
        return left > IME_CAND_N ? IME_CAND_N : left;
    }
    if (kr == IME_KR_ACT)
        return 4;
    if (kr == 2)
        return (int)strlen(ime_row(2)) + 1;   /* 多出的第 0 列 = 符号页键 */
    return (int)strlen(ime_row(kr));
}

/* 该行现在是否存在（候选行只在有候选时存在；其余行恒在）。 */
static bool ime_krow_exists(int kr)
{
    return kr != IME_KR_CAND || ime_cand_count() > 0;
}

static void ime_kfocus_clamp(void)
{
    if (!ime_krow_exists(g_kr))
        g_kr = 0;                   /* 候选行没了 → 退回第一排字母 */
    {
        int cnt = ime_kcol_count(g_kr);
        if (cnt <= 0) { g_kc = 0; return; }
        if (g_kc < 0) g_kc = 0;
        if (g_kc >= cnt) g_kc = cnt - 1;
    }
}

static Rect ime_kfocus_rect(void)
{
    ime_kfocus_clamp();
    if (g_kr == IME_KR_CAND)
        return ime_cand_rect(g_kc);
    if (g_kr == IME_KR_ACT)
        return ime_act_rect(g_kc);
    if (g_kr == 2 && g_kc == 0)
        return ime_sym_rect();
    return ime_key_rect(g_kr, g_kr == 2 ? g_kc - 1 : g_kc);
}

static bool ime_rect_is_focus(Rect r)
{
    Rect f = ime_kfocus_rect();
    return r.x == f.x && r.y == f.y && r.w == f.w && r.h == f.h;
}

/* 十字键移动焦点（1 步一格），A 键确认由 dockui_ime_keys 调用。 */
static void ime_kfocus_move(u32 down)
{
    ime_kfocus_clamp();
    if (down & KEY_DLEFT) {
        int cnt = ime_kcol_count(g_kr);
        if (g_kr == IME_KR_CAND && g_kc == 0 && g_cpage > 0) {
            --g_cpage;              /* 候选行左越界 → 上一页末位（L/R 已让给切格） */
            g_kc = ime_kcol_count(IME_KR_CAND) - 1;
            if (g_kc < 0) g_kc = 0;
        } else {
            g_kc = (cnt > 0) ? (g_kc + cnt - 1) % cnt : 0;   /* 行内循环 */
        }
    } else if (down & KEY_DRIGHT) {
        int cnt = ime_kcol_count(g_kr);
        if (g_kr == IME_KR_CAND && cnt > 0 && g_kc == cnt - 1 &&
            (g_cpage + 1) * IME_CAND_N < ime_cand_count()) {
            ++g_cpage;              /* 候选行右越界 → 下一页首位 */
            g_kc = 0;
        } else {
            g_kc = (cnt > 0) ? (g_kc + 1) % cnt : 0;
        }
    } else if (down & KEY_DUP) {
        if (g_kr == IME_KR_CAND) { /* 已经在最上面，不动 */ }
        else if (g_kr == 0) {
            if (ime_cand_count() > 0) { g_kr = IME_KR_CAND; g_kc = 0; }
        } else {
            g_kr--;
        }
    } else if (down & KEY_DDOWN) {
        if (g_kr == IME_KR_ACT) { /* 已经在最下面 */ }
        else if (g_kr == 3) g_kr = IME_KR_ACT;
        else g_kr++;
    }
    ime_kfocus_clamp();
}

/* A 键确认：转成该键中心的触摸，复用 dockui_ime_touch 的唯一实现。 */
static void ime_kfocus_press(void);

/* ★★ 2026-12-26 改版：光标 + 输入法模式
 *
 * 之前所有输入都只能**追加到末尾**，退格键又只删拼音串 ——
 * 打上去的中文压根删不掉，也没法改中间一个字。
 * 现在 g_cur 是目标缓冲里的字节下标（始终落在 UTF-8 码点边界）：
 *   · 拼音上屏 / 英文 / 数字 / 空格 都**插在光标处**，插完光标跟着往后走
 *   · 退格删光标前一个字符（拼音串非空时删的是最后一个拼音字母）
 *   · 点顶部内容框 = 把光标移到离手指最近的字缝 */
#define IME_MODE_ZH  0
#define IME_MODE_EN  1
#define IME_MODE_SYS 2   /* 系统键盘（三态循环的中间展示态；确认后才发 g_sys_req） */
static size_t g_cur;
static int    g_ime_mode;
static bool   g_sys_req;     /* 请求宿主张开系统软键盘（swkbd 无法自绘） */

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

/* ---- 输入框排版（2026-12-26 改版）----------------------------------------
 * 顶部内容框是唯一的"我打了什么"的权威显示：把已上屏文字 + 光标处的
 * 拼音串（用 [ ] 括起来）拼成一串，按像素宽度折行，只显示光标所在
 * 的两行（光标在长文里移动时自动滚窗）。点框 = 把光标放到最近的字缝。 */

static char *ime_buf(size_t *cap)
{
    if (g_ime_dst) { if (cap) *cap = g_ime_cap; return g_ime_dst; }
    if (cap) *cap = txt_cap();
    return txt();
}

static void ime_cur_clamp(void)
{
    char  *d = ime_buf(NULL);
    size_t len = strlen(d);

    if (g_cur > len) g_cur = len;
    while (g_cur > 0 && ((unsigned char)d[g_cur] & 0xC0) == 0x80)
        g_cur--;
}

static int ime_cp_len(const char *s)
{
    unsigned char c = (unsigned char)s[0];

    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static int ime_cp_w(const char *s, int avail)
{
    char cp[8];
    int  n = ime_cp_len(s);

    if (n > avail) n = avail;
    if (n > 7) n = 7;
    memcpy(cp, s, (size_t)n);
    cp[n] = '\0';
    return text_width(cp);
}

/* 删光标前一个字符（整码点）。空文本 / 光标在头时什么都不做。 */
static bool ime_del_back(void)
{
    char  *d = ime_buf(NULL);
    size_t len, prev;

    ime_cur_clamp();
    if (g_cur == 0)
        return false;
    len  = strlen(d);
    prev = g_cur - 1;
    while (prev > 0 && ((unsigned char)d[prev] & 0xC0) == 0x80)
        prev--;
    memmove(d + prev, d + g_cur, len - g_cur + 1);
    g_cur = prev;
    app_note("ime: del cur=%d", (int)g_cur);
    return true;
}

#define IME_VIEW_MAX 16
typedef struct {
    char shown[320];              /* dst 基础上在光标处插入 "[拼音]" 的整串 */
    int  ls[IME_VIEW_MAX + 1];    /* 每行起始字节；ls[nlines] = 总长 */
    int  nlines;
    int  caret;                   /* shown 里的光标位置 */
    int  comp_at, comp_len;       /* "[拼音]" 的起点与长度；无拼音时 comp_at=-1 */
    int  v0;                      /* 可见窗口的起始行 */
} ImeView;

static void ime_view_build(ImeView *v, const char *pin, const char *dst)
{
    size_t dl = strlen(dst);
    int n, len, i;
    float w = 0;

    if (g_cur > dl) g_cur = dl;
    while (g_cur > 0 && ((unsigned char)dst[g_cur] & 0xC0) == 0x80)
        g_cur--;

    snprintf(v->shown, sizeof v->shown, "%.*s", (int)g_cur, dst);
    n = (int)strlen(v->shown);
    v->comp_at = -1;
    v->comp_len = 0;
    if (pin && pin[0]) {
        v->comp_at = n;
        snprintf(v->shown + n, sizeof v->shown - (size_t)n, "[%s]", pin);
        n = (int)strlen(v->shown);
        v->comp_len = n - v->comp_at;
    }
    snprintf(v->shown + n, sizeof v->shown - (size_t)n, "%s", dst + g_cur);
    v->caret = (int)g_cur;

    len = (int)strlen(v->shown);
    v->nlines = 1;
    v->ls[0] = 0;
    i = 0;
    while (i < len) {
        int cl = ime_cp_len(v->shown + i);
        int cw;

        if (i + cl > len) cl = len - i;
        cw = ime_cp_w(v->shown + i, cl);
        if (w + cw > IME_BOX_TW && i > v->ls[v->nlines - 1] && v->nlines < IME_VIEW_MAX) {
            v->ls[v->nlines++] = i;
            w = 0;
        }
        w += cw;
        i += cl;
    }
    v->ls[v->nlines] = len;

    {
        int cl = 0;
        int k;

        for (k = 0; k < v->nlines; ++k)
            if (v->caret >= v->ls[k]) cl = k;
        v->v0 = (cl >= 2) ? cl - 1 : 0;
        if (v->v0 < 0) v->v0 = 0;
        if (v->v0 > v->nlines - 1) v->v0 = v->nlines - 1;
    }
}

/* 点内容框 → 光标移到离点击位置最近的字缝（上下半按可见两行分）。 */
static void ime_cursor_from_tap(int tx, int ty)
{
    static ImeView v;
    int li, start, end, i, best;
    float acc = 0, bestd = 1e9f, txr;
    size_t dl;

    ime_view_build(&v, ime_input(), ime_dst_now());
    li = (ty < (int)(IME_BOX_Y + IME_BOX_H * 0.5f)) ? v.v0 : v.v0 + 1;
    if (li >= v.nlines) li = v.nlines - 1;
    if (li < 0) return;

    start = v.ls[li];
    end   = v.ls[li + 1];
    txr   = (float)tx - IME_BOX_TX;
    best  = start;
    i     = start;
    for (;;) {
        float d = acc - txr;
        if (d < 0) d = -d;
        if (d < bestd) { bestd = d; best = i; }
        if (i >= end) break;
        {
            int cl = ime_cp_len(v.shown + i);
            if (i + cl > end) cl = end - i;
            acc += (float)ime_cp_w(v.shown + i, cl);
            i += cl;
        }
    }

    /* shown 下标 → dst 下标：拼音串是"虚拟"的，光标不能落进它中间 */
    if (v.comp_len > 0 && best > v.comp_at) {
        best = (best >= v.comp_at + v.comp_len) ? best - v.comp_len : v.comp_at;
    }
    dl = strlen(ime_dst_now());
    if (best < 0) best = 0;
    if ((size_t)best > dl) best = (int)dl;
    {
        const char *d = ime_dst_now();

        while (best > 0 && ((unsigned char)d[best] & 0xC0) == 0x80)
            best--;
    }
    g_cur = (size_t)best;
    app_note("ime: cur=%d", (int)g_cur);
}

/* ★ 2026-12-28：十字键移动光标（之前只能点框）。
 *   ←/→ 按码点走一格（UTF-8 边界）；↑/↓ 换到相邻可见行，按横向像素
 *   找最近字缝（与点框同一套算法）。拼音串 [..] 是虚拟段，光标不落进去。 */
static void ime_cursor_step(int dir)
{
    char  *d = ime_buf(NULL);
    size_t len;

    ime_cur_clamp();
    len = strlen(d);
    if (dir < 0) {
        size_t p;

        if (g_cur == 0)
            return;
        p = g_cur - 1;
        while (p > 0 && ((unsigned char)d[p] & 0xC0) == 0x80)
            p--;
        g_cur = p;
    } else {
        int cl;

        if (g_cur >= len)
            return;
        cl = ime_cp_len(d + g_cur);
        if (g_cur + (size_t)cl > len)
            g_cur = len;
        else
            g_cur += (size_t)cl;
    }
    app_note("ime: cur=%d", (int)g_cur);
}

static void ime_cursor_vmove(int dir)
{
    static ImeView v;
    int   li = 0, best, i, end;
    float acc = 0.0f, txr, bestd = 1e9f;

    ime_view_build(&v, ime_input(), ime_dst_now());
    for (int k = 0; k < v.nlines; ++k)
        if (v.caret >= v.ls[k])
            li = k;
    {
        int  a = v.ls[li], ln = v.caret - a;
        char pre[320];

        if (ln < 0) ln = 0;
        if (ln > (int)sizeof pre - 1) ln = (int)sizeof pre - 1;
        memcpy(pre, v.shown + a, (size_t)ln);
        pre[ln] = '\0';
        txr = (float)text_width(pre);
    }
    li += dir;
    if (li < 0 || li >= v.nlines)
        return;

    best = v.ls[li];
    i    = best;
    end  = v.ls[li + 1];
    for (;;) {
        float d = acc - txr;

        if (d < 0) d = -d;
        if (d < bestd) { bestd = d; best = i; }
        if (i >= end) break;
        {
            int cl = ime_cp_len(v.shown + i);

            if (i + cl > end) cl = end - i;
            acc += (float)ime_cp_w(v.shown + i, cl);
            i += cl;
        }
    }
    if (v.comp_len > 0 && best > v.comp_at)
        best = (best >= v.comp_at + v.comp_len) ? best - v.comp_len : v.comp_at;
    {
        size_t dl = strlen(ime_dst_now());
        const char *s = ime_dst_now();

        if (best < 0) best = 0;
        if ((size_t)best > dl) best = (int)dl;
        while (best > 0 && ((unsigned char)s[best] & 0xC0) == 0x80)
            best--;
        g_cur = (size_t)best;
    }
    app_note("ime: cur=%d", (int)g_cur);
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
#define IME_ID_SYM         150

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
    g_cur = strlen(dst);
    g_ime_mode = IME_MODE_EN;   /* 填 Key / 网址 / 模型名这类字段：默认英文直输 */
    g_sys_req = false;
    snprintf(g_ime_title, sizeof g_ime_title, "%s", title ? title : "");
    return true;
}

void dockui_edit_close(void)
{
    g_task_naming = false;
    g_ime = false;
    g_ime_edit = false;
    g_ime_sendable = false;
    g_send_req = false;
    g_sys_req = false;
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
    g_cur = 0;                   /* 整串替换：从头上写（ime_append 会插在光标处） */
    return ime_append(utf8);
}

/* 把第 i 个候选追加到文本末尾。写不下就整字拒绝（不截半个汉字）。 */
/* 追加一段 UTF-8 字面量（数字、符号、空格、脚本注入的整串）。
 * **不经过拼音引擎** —— 这些字符没有候选，也不该被当成拼音。 */
static bool ime_append(const char *utf8)
{
    char  *dst;
    size_t cap, len, need;

    if (!utf8 || !utf8[0])
        return true;
    dst = ime_buf(&cap);
    ime_cur_clamp();
    len  = strlen(dst);
    need = strlen(utf8);
    if (len + need + 1 > cap) {
        app_status_set("文本已满（%d 字节）", (int)len);
        return false;
    }
    /* 插在光标处：光标默认在末尾时与旧行为一致；点了框中间就插在中间 */
    memmove(dst + g_cur + need, dst + g_cur, len - g_cur + 1);
    memcpy(dst + g_cur, utf8, need);
    g_cur += need;
    return true;
}

static void ime_commit_idx(int i)
{
    const char *c = ime_cand(i);

    if (!c || !c[0])
        return;
    /* 上屏 = 把候选插在光标处（ime_append 内部处理容量/整字拒绝） */
    if (!ime_append(c))
        return;
    ime_commit(i, (char[16]){0}, 16);      /* 只为清掉拼音串 */
    g_cpage = 0;
}

void dockui_render_ime(void)
{
    static ImeView v;
    const char *pin = ime_input();
    const char *dst = ime_dst_now();
    int n = ime_cand_count();
    int pages = (n + IME_CAND_N - 1) / IME_CAND_N;

    ime_view_build(&v, pin, dst);

    /* ---- 顶部内容框（常显：两行文字 + 光标） ---- */
    {
        Rect box = { IME_BOX_X, IME_BOX_Y, IME_BOX_W, IME_BOX_H, 0 };
        int cline = 0, k;

        w_panel(&box, w_c(C_SLOT_BG), w_c(C_SLOT_ACCENT));
        r_round_rect(&(Rect){ IME_BOX_X + 3.0f, IME_BOX_Y + 4.0f, 3.0f, IME_BOX_H - 8.0f, 0 }, w_c(C_SLOT_ACCENT), 1.5f);
        for (k = 0; k < v.nlines; ++k)
            if (v.caret >= v.ls[k]) cline = k;

        if (!v.shown[0]) {
            w_line(IME_BOX_TX, IME_BOX_L0 + 2.0f, IME_BOX_TW, "输入内容会显示在这里",
                   w_c(C_SLOT_MUTED));
        } else {
            for (k = 0; k < 2; ++k) {
                int li = v.v0 + k;
                int a, b, ln;
                char lb[320];

                if (li >= v.nlines) break;
                a = v.ls[li];
                b = v.ls[li + 1];
                ln = b - a;
                if (ln > (int)sizeof lb - 1) ln = (int)sizeof lb - 1;
                memcpy(lb, v.shown + a, (size_t)ln);
                lb[ln] = '\0';
                if (!lb[0]) break;
                w_line(IME_BOX_TX, k == 0 ? IME_BOX_L0 : IME_BOX_L1, IME_BOX_TW, lb,
                       w_c(C_SLOT_FG));
            }
        }

        /* 光标：2px 粗竖线（跟着内容一起滚窗） */
        if (v.shown[0] && cline >= v.v0 && cline < v.v0 + 2) {
            int a = v.ls[cline], ln = v.caret - a;
            char pre[320];
            float cx, cy;

            if (ln < 0) ln = 0;
            if (ln > (int)sizeof pre - 1) ln = (int)sizeof pre - 1;
            memcpy(pre, v.shown + a, (size_t)ln);
            pre[ln] = '\0';
            cx = IME_BOX_TX + (float)text_width(pre);
            cy = (cline == v.v0) ? IME_BOX_L0 : IME_BOX_L1;
            r_rect(&(Rect){ cx, cy, 2.0f, 16.0f, 0 }, w_c(C_SLOT_ACCENT));
        }
    }

    /* ---- 候选行（拼音有候选才画；没候选时给一句模式提示） ---- */
    if (n > 0) {
        int base, i;

        if (pages < 1) pages = 1;
        if (g_cpage >= pages) g_cpage = pages - 1;
        base = g_cpage * IME_CAND_N;

        for (i = 0; i < IME_CAND_N; ++i) {
            Rect r = ime_cand_rect(i);
            int k = base + i;
            /* ⚠️ ime_cand() 可能返回 NULL（引擎内部缓冲失效/该位无候选）。
             * 直接把 NULL 交给 w_button 会在绘制阶段崩，宁可不画也不崩。 */
            const char *c = (k < n) ? ime_cand(k) : NULL;
            const bool hit = app_touch_on(&r) || ime_flashing(IME_ID_CAND(i)) ||
                             ime_rect_is_focus(r);

            if (c && c[0])
                w_button(&r, c,
                         hit ? (W_BTN_SELECTED | W_BTN_PRESSED)
                             : (k == 0 ? W_BTN_PRIMARY : W_BTN_SOFT));
            else
                w_button(&r, " ", W_BTN_DISABLED);
        }
        if (pages > 1) {
            char pg[16];

            snprintf(pg, sizeof pg, "%d/%d", g_cpage + 1, pages);
            w_line(IME_PAGE_X, IME_PAGE_Y, 50.0f, pg, w_c(C_SLOT_MUTED));
        }
    } else {
        const char *hint;

        if (g_ime_mode == IME_MODE_SYS)
            hint = "系统键盘已选 · 再点一次左下按钮打开";
        else if (g_ime_mode == IME_MODE_EN)
            hint = "英文输入法 · 直接打字";
        else if (pin[0])
            hint = "没有候选 · 按 X 删拼音";
        else
            hint = "中文输入法 · 打字母出候选";
        w_line((float)W_BOT_MARGIN, IME_CAND_Y + 2.0f, (float)W_BOT_USABLE,
               hint, w_c(C_SLOT_MUTED));
        /* 候选行空闲时右端提示语音键（ZL）—— 键盘展开时语音标识不再消失。 */
        {
            int hw = text_width(hint);
            int rw = text_width("按住ZL说话");

            if (hw + rw + 16 <= W_BOT_USABLE) {
                float rx = (float)(R_BOT_W - W_BOT_MARGIN) - (float)rw;

                w_line(rx, IME_CAND_Y + 2.0f, (float)rw, "按住ZL说话",
                       w_c(C_SLOT_ACCENT));
            }
        }
    }

    /* ---- 字母/数字/符号键（4 行，几何与旧版一致） ---- */
    for (int row = 0; row < IME_ROW_N; ++row) {
        const char *keys = ime_row(row);
        int len = (int)strlen(keys);

        for (int col = 0; col < len; ++col) {
            Rect r = ime_key_rect(row, col);
            char k[2] = { keys[col], 0 };
            const bool hit = app_touch_on(&r) || ime_flashing(IME_ID_KEY(row, col)) ||
                             ime_rect_is_focus(r);

            w_button(&r, k, hit ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_SOFT);
        }
    }

    /* 符号页开关（"123"/"abc"）：第三排左边空位 */
    {
        Rect rs = ime_sym_rect();
        const int hit = app_touch_on(&rs) || ime_flashing(IME_ID_SYM) ||
                        ime_rect_is_focus(rs);

        w_button(&rs, g_sym_page ? "abc" : "123",
                 hit ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_SOFT);
    }

    /* ---- 底栏：输入法切换 / 空格 / 退格 / 上屏 / 大发送 ---- */
    {
        Rect a0 = ime_act_rect(0), a1 = ime_act_rect(1), a2 = ime_act_rect(2);
        Rect a3 = ime_act_rect(3);
        const int hit0 = app_touch_on(&a0) || ime_flashing(IME_ID_ACT(0)) ||
                         ime_rect_is_focus(a0);
        const int hit1 = app_touch_on(&a1) || ime_flashing(IME_ID_ACT(1)) ||
                         ime_rect_is_focus(a1);
        const int hit2 = app_touch_on(&a2) || ime_flashing(IME_ID_ACT(2)) ||
                         ime_rect_is_focus(a2);
        const int hit3 = app_touch_on(&a3) || ime_flashing(IME_ID_ACT(3)) ||
                         ime_rect_is_focus(a3);
        const char *mode_lbl = (g_ime_mode == IME_MODE_EN) ? "英文输入"
                             : (g_ime_mode == IME_MODE_SYS) ? "系统键盘" : "中文输入";

        w_button(&a0, mode_lbl,
                 hit0 ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_SOFT);
        /* 空格放大（宽 106），不再跟「删除」一样只有 42 宽。 */
        w_button(&a1, "空格", hit1 ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_SOFT);
        w_button(&a2, "删除", hit2 ? (W_BTN_SELECTED | W_BTN_PRESSED) : W_BTN_SOFT);
        w_button(&a3, g_ime_sendable ? "发送" : "收起",
                 hit3 ? (W_BTN_SELECTED | W_BTN_PRESSED)
                      : (g_ime_sendable ? W_BTN_PRIMARY : W_BTN_SOFT));
    }
}

/* 退格：拼音串非空先删拼音字母；否则删光标前一个字符
 * （2026-12-26 之前这里**只**删拼音，上屏的文字根本删不掉）。 */
static void ime_do_backspace(void)
{
    g_cpage = 0;
    if (g_ime_mode == IME_MODE_ZH && ime_input()[0]) {
        ime_backspace();
        return;
    }
    ime_del_back();
}

/* 空格：中文把当前候选上屏（若有）再补空格；英文直接空格 */
static void ime_do_space(void)
{
    if (g_ime_mode == IME_MODE_ZH && ime_cand_count() > 0)
        ime_commit_idx(0);
    ime_append(" ");
}

/* 底栏「输入法」键：中文 → 英文 → 系统（只有能发送的键盘给系统这一档） */
/* 底栏左一格的三态循环（2026-12-27 用户要求）：
 *   中文输入 → 英文输入 → 系统键盘（按钮上明确显示这三个名字）。
 * 前两步只换自绘键盘的模式/按钮文案；停在「系统键盘」时再点一次才真正
 * 发 g_sys_req 调起系统软键盘 —— 不会一点就闪没，也能在模拟器里安全验三态。 */
static void ime_mode_cycle(void)
{
    if (g_ime_mode == IME_MODE_ZH) {
        g_ime_mode = IME_MODE_EN;
        app_status_set("英文输入法：字母直接上屏");
        app_note("ime: mode=EN");
        return;
    }
    if (g_ime_mode == IME_MODE_EN && g_ime_sendable) {
        g_ime_mode = IME_MODE_SYS;
        app_status_set("已选系统键盘（再点一次「系统键盘」打开）");
        app_note("ime: mode=SYS");
        return;
    }
    if (g_ime_mode == IME_MODE_SYS && g_ime_sendable) {
        /* 调起系统软键盘：宿主看到 g_sys_req 会开 swkbd 并收起本键盘 */
        g_sys_req = true;
        app_status_set("切换到系统输入法");
        app_note("ime: sysreq");
        return;
    }
    g_ime_mode = IME_MODE_ZH;
    app_status_set("中文输入法：打字母出候选");
    app_note("ime: mode=ZH");
}

bool dockui_ime_take_sysreq(void)
{
    if (!g_sys_req)
        return false;
    g_sys_req = false;
    return true;
}

bool dockui_ime_touch(int tx, int ty)
{
    int n = ime_cand_count();

    /* 顶部内容框：点一下把光标移到最近的字缝（可改/删中间的字） */
    if (w_hit(&(Rect){ IME_BOX_X, IME_BOX_Y, IME_BOX_W, IME_BOX_H, 0 }, tx, ty)) {
        ime_cursor_from_tap(tx, ty);
        return true;
    }

    /* 候选（按页） */
    if (n > 0) {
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
                if (ch >= 'a' && ch <= 'z' && g_ime_mode == IME_MODE_ZH) {
                    /* 中文模式：字母进拼音引擎（可能要组候选） */
                    if (!ime_push(ch))
                        app_status_set("输入串满了（%d 字母）", IME_INPUT_MAX);
                } else {
                    /* 中文模式下的数字/符号先把候选上屏（"ni1" 不卡拼音）；
                     * 英文模式的字母/数字/符号直接插在光标处 */
                    if (g_ime_mode == IME_MODE_ZH && ime_cand_count() > 0)
                        ime_commit_idx(0);
                    ime_append((char[2]){ ch, 0 });
                }
                return true;
            }
        }
    }

    /* 符号页开关 */
    {
        Rect rs = ime_sym_rect();

        if (w_hit(&rs, tx, ty)) {
            ime_flash(IME_ID_SYM);
            g_sym_page = !g_sym_page;
            g_cpage = 0;
            return true;
        }
    }

    /* 底栏动作 */
    {
        Rect a0 = ime_act_rect(0), a1 = ime_act_rect(1), a2 = ime_act_rect(2);
        Rect a3 = ime_act_rect(3);

        if (w_hit(&a0, tx, ty)) { ime_flash(IME_ID_ACT(0)); ime_mode_cycle(); return true; }
        if (w_hit(&a1, tx, ty)) { ime_flash(IME_ID_ACT(1)); ime_do_space(); return true; }
        if (w_hit(&a2, tx, ty)) { ime_flash(IME_ID_ACT(2)); ime_do_backspace(); return true; }
        if (w_hit(&a3, tx, ty)) {
            ime_flash(IME_ID_ACT(3));
            /* 还在拼的那一段先上屏，再决定发还是收 */
            if (g_ime_mode == IME_MODE_ZH && ime_cand_count() > 0)
                ime_commit_idx(0);
            if (g_ime_sendable) g_send_req = true;
            else                g_ime     = false;
            return true;
        }
    }

    return true;      /* 键盘展开时，点空白也不该穿透到别的面板 */
}

/* A 键确认的实现：见文件前面「键盘焦点模型」注释。 */
static void ime_kfocus_press(void)
{
    Rect r = ime_kfocus_rect();

    dockui_ime_touch((int)(r.x + r.w * 0.5f), (int)(r.y + r.h * 0.5f));
    /* 记一笔"实体键按下了哪个位置的键、按完输入框有多少字节"：
     * 验收据此验证"十字键移动 + A 确实打出了字"（而不是只有光标在跑）。 */
    app_note("ime: keypress focus=%d,%d -> in=%d pin=%d",
             g_kr, g_kc, (int)strlen(ime_buf(NULL)),
             (int)strlen(ime_input()));
}

void dockui_ime_keys(u32 down)
{
    /* ★★ 2026-12-27：十字键 = **在键位网格上选键**（不再移动文本光标）。
     *
     *   以前这里是 ime_cursor_step（只移动文本框光标、不产生字母），
     *   于是用实体键打字的人按了十字键只看到光标在跑、字一个没多 ——
     *   这就是用户报的"输入法极其不灵敏"的真身（详见焦点模型注释）。
     *   现在十字键选键、A 输入（走 ime_kfocus_press → dockui_ime_touch）。
     *   需要改已上屏的中间文字时，用**手点内容框**（ime_cursor_from_tap）。 */
    if (down & (KEY_DLEFT | KEY_DRIGHT | KEY_DUP | KEY_DDOWN)) {
        ime_kfocus_move(down);
        return;
    }

    /* 翻页：L/R 两个键 */
    if (down & KEY_L) { ime_flash(IME_ID_ACT(0));
                        if (g_cpage > 0) --g_cpage; return; }
    if (down & KEY_R) { ime_flash(IME_ID_ACT(0)); ++g_cpage; return; }

    /* B 不在这里处理：宿主屏（sc_chat / sc_keyedit 等）在自己开头统一接管 */
    if (down & KEY_A) { ime_kfocus_press(); return; }
    if (down & KEY_X) { ime_flash(IME_ID_ACT(2)); ime_do_backspace(); return; }

    /* 对话页（g_ime_sendable）：
     *   Y      = 先上屏，再登记发送
     *   SELECT = 收起键盘（不发送，字留在输入框里）
     * 别的宿主：Y = 空格。 */
    if (g_ime_sendable && (down & KEY_Y)) {
        ime_flash(IME_ID_ACT(3));
        if (g_ime_mode == IME_MODE_ZH && ime_cand_count() > 0)
            ime_commit_idx(0);
        g_send_req = true;
        return;
    }

    if (g_ime_sendable && (down & KEY_SELECT)) {
        ime_flash(IME_ID_ACT(3));
        if (g_ime_mode == IME_MODE_ZH && ime_cand_count() > 0)
            ime_commit_idx(0);
        g_ime = false;              /* 只收起键盘；字已经在上屏目标里了 */
        return;
    }

    if (down & KEY_Y) {             /* 非对话页：Y = 空格 */
        ime_flash(IME_ID_ACT(1));
        ime_do_space();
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
        const int lh = text_line_h();
        float     yy = PANEL_Y0;

        r_text_scale_set(app_text_scale());
        /* ★ 2026-12-18：w_line → text_draw（带底边裁剪的折行）。
         *   HTML 的一段正文常常几十个字，w_line 会把它截在屏幕右边
         *   （超宽部分直接看不见，连省略号都没有）。现在按 w 折行，
         *   画到面板底边为止；滚动仍按"文档行"（↑/↓ 一行），一屏能放下
         *   多少行由折行后的实际高度决定。 */
        for (int i = g_top; i < g_doc.count && yy < PANEL_BOT; ++i) {
            const HtmlLine *l = &g_doc.line[i];
            Rect   r = { x, yy, w, PANEL_BOT - yy, 0 };
            RColor col = (l->kind == HL_H1 || l->kind == HL_H2 ||
                          l->kind == HL_H3)
                         ? w_c(C_SLOT_ACC_DK) : w_c(C_SLOT_FG);
            int    got = text_draw(&r, l->text, col, lh);

            if (got < 1)
                break;               /* 底边连一行都放不下：这一屏到此为止 */
            yy += (float)(got * lh);
        }
        if (!g_loaded)
            w_wrap(x, PANEL_Y0, w,
                   "AI 写出 .html 后会自动打开在这里（也可在「文件」里选）",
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
 * 而所有按键都被占了，唯一不冲突的位置就是这里。
 *
 * ★ 2026-12-18：5 → 6。第 6 行是「回到底部」—— 同样是命令行。
 * 上屏的对话能滚很长，摇杆一格一格往回推要好久才能回到最新；
 * 用户要的是一颗"直接滚到最底下"的按钮。3DS 只有下屏能摸，
 * 所以它在这儿（第 6 行 y=176..200，页脚在 214，不压）。
 * 宿主（对话页）注册两个回调：at_bottom() 只影响值列那句话
 * （"已在最新" / "按 A 跳到最新"），run() 才是真的滚。 */
#define OPT_ROWS  6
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

/* 「回到底部」这一行（第 6 行，2026-12-18）的宿主回调。
 * at_bottom() 为真时值列显示「已在最新」，否则显示「按 A 跳到最新」；
 * run() 是按下 A / 点一下之后要做的（对话页那边：滚到最新 + 重新跟随）。
 * 没注册就整行灰着 —— 与复制代码那一行同一个规矩。 */
static bool (*g_jump_at)(void);
static void (*g_jump_run)(void);

void dockui_opt_set_jump(bool (*at_bottom)(void), void (*run)(void))
{
    g_jump_at  = at_bottom;
    g_jump_run = run;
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
    if (i == 5)
        return g_jump_run != NULL;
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
    case 5:
        /* 已经是"最新"时说已在，否则告诉他按 A 就能跳 —— 值列是这个面板
         * 唯一能显示状态的地方（命令行的值不是档位，读起来像按钮说明）。 */
        snprintf(out, n, "%s", (g_jump_at && g_jump_at()) ? S(S1031) : S(S1030));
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
           : i == 2 ? S(S0858) : i == 4 ? S(S0986)
           : i == 5 ? S(S1029) : S(S0860));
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

    /* 第 5、6 行是**命令**不是旋钮：左右键对它们没有意义。
     * 不早退的话会掉进 default，去改别的设置 —— 那种"按左键把语言改了"
     * 的 bug 在屏上完全看不出来。 */
    if (i >= 4)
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

    /* ★ 2026-12-28：卡片化 —— 面板 + 行分隔线 + 选中行浅青底/左侧主色条。
     *   几何（OPT_Y0 / OPT_H / 行距）和触摸命中区一个像素都不动。 */
    {
        Rect card = { 6.0f, OPT_Y0 - 2.0f, (float)(R_BOT_W - 12),
                      (float)OPT_ROWS * (OPT_H + 2.0f) + 2.0f, 0 };

        w_panel(&card, w_c(C_SLOT_PANEL), w_c(C_SLOT_LINE));
    }

    for (int i = 0; i < OPT_ROWS; ++i) {
        char lab[40], val[40];
        Rect r;
        const bool on  = opt_avail(i);
        const bool sel = on && (i == g_opt_sel);

        r.x = x;
        r.y = OPT_Y0 + (float)i * (OPT_H + 2.0f);
        r.w = w;
        r.h = OPT_H;

        opt_label(i, lab, sizeof lab);
        opt_value(i, val, sizeof val);

        if (sel) {
            r_round_rect(&(Rect){ r.x + 2.0f, r.y - 1.0f, w - 4.0f, r.h, 0 },
                         w_c(C_SLOT_ACC_LT), 5.0f);
            r_round_rect(&(Rect){ r.x + 5.0f, r.y + 3.0f, 3.0f, r.h - 8.0f, 0 },
                         w_c(C_SLOT_ACCENT), 1.5f);
        }
        if (i < OPT_ROWS - 1)
            r_hline(r.x + 8.0f, r.y + r.h, w - 16.0f, w_c(C_SLOT_LINE));

        r_text(&(Rect){ x + 12.0f, r.y + 3.0f, w - 108.0f, 16, 0 }, lab,
               !on ? w_c(C_SLOT_FAINT)
                   : (sel ? w_c(C_SLOT_ACC_DK) : w_c(C_SLOT_FG)));

        {
            int vw = text_width(val);
            RColor vc = !on ? w_c(C_SLOT_FAINT)
                            : (sel ? w_c(C_SLOT_ACCENT) : w_c(C_SLOT_ACC_DK));

            r_text(&(Rect){ (float)(R_BOT_W - 12 - vw), r.y + 3.0f,
                            (float)(vw + 2), 16, 0 }, val, vc);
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
            if (i == 5) {           /* 「回到底部」同理：点一下就跳 */
                if (g_jump_run)
                    g_jump_run();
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
    /* 第 5/6 行是命令：A = 执行，左右键什么都不做（opt_step 里已经早退）。 */
    if (down & KEY_A) {
        if (g_opt_sel == 4) {
            if (g_copy_run && opt_avail(4))
                g_copy_run();
            return;
        }
        if (g_opt_sel == 5) {
            if (g_jump_run)
                g_jump_run();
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
            /* 「拼音」→ 中文输入法键盘。宿主绑了文本缓冲时允许直接发送 */
            dockui_ime_open_mode(DOCKUI_IME_MODE_ZH);
            if (g_txt_dst) g_ime_sendable = true;
            app_status_set("中文输入法：打字母，选候选");
            return true;
        }
        if (w_hit(&(Rect){ 164.0f, 126.0f, 146.0f, 36.0f, 0 }, tx, ty)) {
            /* 「英文键盘」→ 英文输入法键盘（底栏还能再切到系统输入法） */
            dockui_ime_open_mode(DOCKUI_IME_MODE_EN);
            if (g_txt_dst) g_ime_sendable = true;
            app_status_set("英文输入法：字母直接上屏");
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
                    if (i == PANEL_BROWSE)
                        dockui_browse_latest();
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
        if (g_panel == PANEL_BROWSE) dockui_browse_latest();
        return;
    }
    if (down & (KEY_RIGHT | KEY_R)) {
        g_panel = (g_panel + 1) % PANEL_N;
        g_sel = 0;
        if (g_panel == PANEL_FILE) scan_files();
        if (g_panel == PANEL_BROWSE) dockui_browse_latest();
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
        /* Y = 重读最新 HTML（文件被改写 / 又做出新的时，不必切走再切回来） */
        if (down & KEY_Y)    { dockui_browse_latest(); return; }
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
void dockui_ime_open_mode(int mode)
{
    ime_reset();
    g_cpage = 0;
    g_kr = 0;
    g_kc = 0;                   /* 每次展开键盘，键位焦点都回 (0,0)，不留在底栏 */
    g_ime = true;
    g_ime_sendable = false;     /* 由宿主自己显式打开（见 allow_send） */
    /* 上一次会话可能留了一个没被取走的"发送"登记。
     * 不清的话，这次刚打开键盘就会自己发一条 —— 而且那条是上一轮的文字。 */
    g_send_req = false;
    g_sys_req = false;
    g_ime_mode = (mode == DOCKUI_IME_MODE_EN) ? IME_MODE_EN : IME_MODE_ZH;
    /* 光标接在已有文字末尾（从打了一半的句子继续打） */
    g_cur = strlen(ime_buf(NULL));
    ime_cur_clamp();
}

int dockui_ime_mode_now(void)
{
    /* 停在「系统键盘」展示态被 sysreq 带走后，回来落回中文输入最顺手 */
    return (g_ime_mode == IME_MODE_EN) ? DOCKUI_IME_MODE_EN : DOCKUI_IME_MODE_ZH;
}

void dockui_ime_open(void)
{
    dockui_ime_open_mode(DOCKUI_IME_MODE_ZH);
}

/* ★ 2026-12-27：把输入光标移到**已上屏文字末尾**。
 * 给语音结果用：asr_apply 是把识别文字**追加到末尾**的，若 g_cur 还停在
 * 文本开头，内容框只显示光标附近两行，新追加的整段就在视野外 ——
 * 用户看到的就是"语音根本没返回"（字其实在缓冲里）。 */
void dockui_ime_cursor_end(void)
{
    char *d = ime_buf(NULL);

    g_cur = d ? strlen(d) : 0;
    ime_cur_clamp();
}

void dockui_ime_close(void)
{
    g_ime = false;
    g_ime_sendable = false;
    g_send_req = false;
    g_sys_req = false;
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
