/*
 * sc_plugins.c -- 插件页（3gx / Luma 插件）
 *
 * ── 为什么要有这一页 ──
 * 插件是**唯一能在"别的程序正在运行"时还活着**的形态（见 docs 的能力矩阵）。
 * 但它一直只能靠电脑往 luma/plugins/ 里拷贝，用户在 3DS 上既看不到装了
 * 什么、也关不掉任何一个 —— 装坏了只能拔卡去电脑上删。
 *
 * ── 2026-11-14 重大调整：插件的**一切**都收到这一页 ──
 * 原来插件的面板里有「翻译/设置/说明/测试」四个按钮，设置页、说明页、
 * 拖动摆放页都做在插件自己里面。用户明确指出这不对：
 *
 *     插件只负责**显示文字**；能不能用、长什么样、在哪显示，
 *     全部在 AIConsole 的「更多 → 插件」页里改。
 *
 * 所以现在这一页是插件的**唯一配置入口**：
 *   A 进入某个插件的子页 → 启用/设置/说明/安装教程
 *
 * ── 数据落在哪 ──
 *   插件文件：sdmc:/luma/plugins/<TID>/<name>.3gx
 *   插件设置：sdmc:/3ds/aiconsole/plugin.ini   ← 这一页写，插件读
 * 设置**不**写进 config.json：那份是主程序的配置，插件进程读它要多背
 * 一整套 JSON 解析；而 plugin.ini 是极简 key=value，插件那边已经在用了。
 *
 * ⚠️ 插件是否真的被加载，最终由 Rosalina 决定（L + 下 + SELECT）。
 *    这一页只能改卡上的文件状态，改不了 Rosalina 的运行时开关 ——
 *    所以页脚必须把这句话说出来，否则用户会以为"这里启用了就该生效"。
 */

#include <3ds.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "keystore.h"      /* 「用哪把 Key」那一行要在已添加的 Key 之间切 */
#include "dock_ui.h"        /* dockui_edit_*：AI 设置页用自绘键盘 */
#include "plugin_agent_bin.h"    /* 内嵌内置插件：plugin/agent/agent.3gx */
#include "plugin_translate_bin.h" /* 内嵌内置插件：plugin/translate/translate.3gx */
#include "screen.h"
#include "uistr.h"
#include "util.h"
#include "widgets.h"

/* 一次最多显示这么多条。插件实际就几个，不做滚动 ——
 * 做滚动要引入"焦点不动、视图动"的另一套状态，为了十几条不值得。 */
/* 列表最上面固定占 2 行（Luma 加载器开关 + 内置 AI 操控员），
 * 总行数 30+18+2 = 50px 起每行 20px：9 行正好放满下屏，所以文件最多 7 条。 */
/* 列表前 3 行固定：加载器 + AI 操控员 + 翻译插件；文件最多 6 条 → 9 行放满下屏 */
#define PLUG_MAX 6
#define PLUG_DIR "sdmc:/luma/plugins"
#define PLUG_NAME 48
#define PLUG_INI "sdmc:/3ds/aiconsole/plugin.ini"

typedef struct {
    char rel[PLUG_NAME];    /* 相对 PLUG_DIR 的路径，如 "default.3gx" */
    char label[PLUG_NAME];  /* 显示用：文件名（含所属 Title ID 前缀） */
    bool on;                /* false = 名字以 .off 结尾 */
    bool global;            /* 直接在 plugins/ 下（全局） */
} PlugItem;

static PlugItem g_it[PLUG_MAX];
static int      g_n;
static int      g_sel;
static int      g_loader = -1;   /* Luma 加载器：1 开 / 0 关 / -1 读不到 config.ini */
static int      g_def_kind = -1; /* default.3gx：-1 无 / 0 外部 / 1 AI操控员 / 2 翻译插件 */
static char     g_msg[128];
static int      g_bplug;         /* 内置插件详情：0=AI操控员 1=翻译插件 */
static int      g_help_which;    /* 说明页：0=翻译 1=AI操控员 */
static bool     g_cfg_bdet;      /* 设置页从内置详情进来（B 回 PM_BDET） */
static int      g_edit_row = -1;
static char     g_ebuf[720];     /* 编辑缓冲（提交后才写回字段/文件） */
static char     g_a_model[64], g_a_base[160], g_a_task[700];
static int      g_a_boot = 1;   /* 开机自启动：开=铺 default.3gx；关=删掉不挂载 */

/* ---- 子页状态 -------------------------------------------------------- */
#define PM_LIST    0
#define PM_DETAIL  1   /* 外部文件详情（luma/plugins 下的文件） */
#define PM_CFG     2   /* 翻译插件设置（plugin.ini） */
#define PM_HELP    3
#define PM_INSTALL 4
#define PM_BDET    5   /* 内置插件详情（AI操控员 / 翻译插件） */
#define PM_ACFG    6   /* AI 操控员设置（agent.ini + agent_task.txt） */
#define ACFG_ROWS  4

#define DETAIL_ROWS 4
/* 9 行：用哪把 Key / 模型 / 显示屏 / 位置 / 宽度 / 高度 / 背板深浅 /
 * 触发键 / 暂停(Beta)。下屏可用高度约 196px，卡片按 18+2 排正好放得下。 */
#define CFG_ROWS    9

static int g_mode = PM_LIST;
static int g_row;

/* plugin.ini 的镜像。字段与 plugin/translate/cfg.c 一一对应，
 * 名字/取值必须**完全一致**，否则插件读不出来（那边按字面值比较）。 */
static struct {
    int screen;     /* 0=下屏 1=上屏 */
    int anchor;     /* 0..8 九宫格 */
    int cols;       /* 面板宽（字符列） */
    int rows;       /* 面板高（字符行） */
    int opacity;    /* 0..3 背板深浅 */
    int trigger;    /* 触发键组合下标 0..7 */
    int beta_pause; /* Beta：显示时暂停游戏 */
} g_pc;

static const char *const k_anchor[9] = {
    "top-left",  "top-center",  "top-right",
    "mid-left",  "center",      "mid-right",
    "bottom-left", "bottom-center", "bottom-right",
};

static const char *const k_anchor_cn[9] = {
    "左上", "上中", "右上",
    "左中", "居中", "右中",
    "左下", "下中", "右下",
};

static const char *const k_trigger[8] = {
    "L+R+SELECT", "L+R+START", "L+R+X", "L+R+Y",
    "L+R+A", "L+R+B", "L+R+上", "SELECT",
};

static const char *const k_screen_cn[2] = { "下屏", "上屏" };

/* 说明 / 安装教程的正文。
 * ⚠️ 这几行是**新加的界面文字**，还没走 i18n 三道闸（见 NOTES）。
 *    英文模式下它们仍显示中文 —— 已知，待补英文后一并生成表。 */
static const char *const k_help[] = {
    "按快捷键唤出翻译面板，再按一次收起。",
    "面板只显示文字，不能在这里改任何东西。",
    "",
    "要改显示屏、位置、宽高、深浅、触发键，",
    "请到这里：更多 → 插件 → 选中插件 → 设置。",
    "",
    "翻译要用能读图的模型（名字带 VL / Vision）。",
    "在 Key 管理里加一把视觉模型的 Key 再选它。",
    NULL,
};

static const char *const k_help_agent[] = {
    "热键（默认 L+R+SELECT，agent.ini 的 hotkey= 可改）",
    "随时呼出/收起面板，遮满整个下屏。",
    "面板：↑↓选择  A切换  B关闭。",
    "  AI 操控 开/关：收起面板后真的开始跑。",
    "  展示上屏：面板里缩略显示当前上屏。",
    "  操作下屏 开/关：关掉后 AI 只看不按。",
    "每步：截上下屏 → 视觉模型 → 注入按键。",
    "任务/模型/接口/开机自启动都在「设置」里改。",
    "设置存在 agent.ini / agent_task.txt。",
    "模型回 done:true 时自动停止。日志：agent.log",
    NULL,
};

static const char *const k_install[] = {
    "1. 列表最上面一行：X 开关 Luma 加载器",
    "   （写 luma/config.ini，重启后生效）",
    "",
    "2. 第二行：按 A 安装内置 AI 操控员",
    "   也可手动放 .3gx 到 luma/plugins/<TID>/",
    "   或 luma/plugins/（对所有游戏生效）",
    "",
    "3. 重启后进游戏按插件快捷键",
    "",
    "加载成功时开机 logo 会闪一下颜色。",
    NULL,
};


static bool ends_with(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

/* 把一个候选文件放进表里。rel 是相对路径，label 是显示名。
 *
 * .off 的判定只看**后缀**：Luma 认的就是这个约定，
 * 我们不去猜"文件里写了什么"，因为插件格式是二进制、没有开关字段。 */
static void add_one(const char *rel, const char *label, bool global)
{
    size_t n;

    if (g_n >= PLUG_MAX)
        return;
    n = strlen(rel);
    if (n == 0 || n >= PLUG_NAME)
        return;
    snprintf(g_it[g_n].rel, sizeof g_it[g_n].rel, "%s", rel);
    snprintf(g_it[g_n].label, sizeof g_it[g_n].label, "%s", label);
    g_it[g_n].on     = !ends_with(rel, ".off");
    g_it[g_n].global = global;
    g_n++;
}

static bool is_plug(const char *name)
{
    return ends_with(name, ".3gx") || ends_with(name, ".3gx.off");
}

/* ---- 内置插件（AI 操控员）与 Luma 插件加载器 ---------------------------
 *
 * 用户要求：插件也在这个软件里统一安装/管理，不必再开 Rosalina 菜单。
 * 两件事都能在 3DS 上直接做：
 *   ① 插件文件就是 luma/plugins/default.3gx（Luma 规则：先找
 *      luma/plugins/<TID>/，没有才用根目录 default.3gx）。
 *      二进制在构建期内嵌（plugin_agent_bin.h，出自 plugin/agent/agent.3gx）。
 *   ② 加载器开关住在 sdmc:/luma/config.ini 的 [rosalina] 段：
 *      plugin_loader_enabled = 1/0（Luma 源码 config_template.ini 原文）。
 *      改完要**重启**才生效 —— 页面上必须说清，否则用户以为按了没反应。 */
#define LUMA_CFG     "sdmc:/luma/config.ini"
#define AGENT_PATH   "sdmc:/luma/plugins/default.3gx"
#define AGENT_BACKUP "sdmc:/luma/plugins/default.3gx.off"
#define AGENT_TASK   "sdmc:/3ds/aiconsole/agent_task.txt"
#define AGENT_MAGIC  "AIConsole-agent-plugin/"
#define TRANSLATE_MAGIC "AIConsole-plugin/"
#define AGENT_INI    "sdmc:/3ds/aiconsole/agent.ini"

static bool file_exists(const char *p)
{
    FILE *f = fopen(p, "rb");

    if (!f)
        return false;
    fclose(f);
    return true;
}

/* 按插件里的唯一标记串认文件身份（agent / translate / 外部）。 */
static bool file_has_magic(const char *path, const char *magic)
{
    const size_t ml = strlen(magic);
    char   buf[2048];
    FILE  *f;
    size_t carry = 0, n;

    f = fopen(path, "rb");
    if (!f)
        return false;
    while ((n = fread(buf + carry, 1, sizeof buf - carry, f)) > 0) {
        size_t total = carry + n;

        for (size_t i = 0; i + ml <= total; ++i)
            if (memcmp(buf + i, magic, ml) == 0) {
                fclose(f);
                return true;
            }
        carry = (total >= ml - 1) ? ml - 1 : total;
        memmove(buf, buf + total - carry, carry);
    }
    fclose(f);
    return false;
}

/* default.3gx 是谁：-1 没有 / 0 外部 / 1 AI操控员 / 2 翻译插件 */
static int default_kind(void)
{
    if (!file_exists(AGENT_PATH))
        return -1;
    if (file_has_magic(AGENT_PATH, AGENT_MAGIC))
        return 1;
    if (file_has_magic(AGENT_PATH, TRANSLATE_MAGIC))
        return 2;
    return 0;
}

/* 读 config.ini 的 [rosalina] plugin_loader_enabled：1 / 0；-1 = 读不到文件。
 * （文件在但没这个键 → 0：Luma 自己的默认就是关。） */
static int luma_loader_read(void)
{
    FILE *f = fopen(LUMA_CFG, "r");
    char  line[256];
    int   sec = 0, val = 0;

    if (!f)
        return -1;
    while (fgets(line, sizeof line, f)) {
        char *s = line;

        while (*s == ' ' || *s == '\t')
            ++s;
        if (*s == '[') {
            sec = (strncmp(s, "[rosalina]", 10) == 0 &&
                   (s[10] == ']' || s[10] == ' ' || s[10] == '\t' ||
                    s[10] == '\r' || s[10] == '\n' || s[10] == '\0'));
            continue;
        }
        if (!sec || *s == ';' || *s == '#' || *s == '\r' || *s == '\n' || !*s)
            continue;
        if (strncmp(s, "plugin_loader_enabled", 21) == 0) {
            char *r = s + 21;

            while (*r == ' ' || *r == '\t')
                ++r;
            if (*r == '=') {
                ++r;
                while (*r == ' ' || *r == '\t')
                    ++r;
                val = atoi(r) ? 1 : 0;
                break;
            }
        }
    }
    fclose(f);
    return val;
}

/* 写 config.ini 的 plugin_loader_enabled：**只改这一处**，其余字节原样保留
 * （注释、别的段、换行符都不动 —— Luma 的配置里还有一堆用户的设置）。
 * 写前留备份 luma_config.bak；先写 .tmp 再替换，替换失败退回直接覆盖。 */
static bool luma_loader_write(int on)
{
    static char in[16384];
    static char out[16896];
    FILE *f;
    size_t n, o = 0;
    const char *p;
    int in_sec = 0, done = 0, sec_seen = 0;

    f = fopen(LUMA_CFG, "rb");
    if (!f)
        return false;
    n = fread(in, 1, sizeof in - 1, f);
    fclose(f);
    if (n == 0 || n >= sizeof in - 1)
        return false;
    in[n] = '\0';

    f = fopen("sdmc:/3ds/aiconsole/luma_config.bak", "wb");
    if (f) {
        fwrite(in, 1, n, f);
        fclose(f);
    }

    p = in;
    while (*p) {
        const char *ls = p;
        const char *le = strchr(p, '\n');
        size_t ll = le ? (size_t)(le - p + 1) : strlen(p);
        const char *q = ls;
        size_t qlen;
        const char *eol = (ll >= 2 && ls[ll - 2] == '\r' && ls[ll - 1] == '\n') ? "\r\n" : "\n";

        p += ll;
        while (q < ls + ll && (*q == ' ' || *q == '\t'))
            ++q;
        qlen = (size_t)((ls + ll) - q);
        while (qlen > 0 && (q[qlen - 1] == '\n' || q[qlen - 1] == '\r'))
            --qlen;

        if (qlen > 0 && q[0] == '[') {
            if (in_sec && !done) {
                char add[48];
                int  al = snprintf(add, sizeof add, "plugin_loader_enabled = %d%s", on, eol);

                if (o + (size_t)al >= sizeof out)
                    return false;
                memcpy(out + o, add, (size_t)al);
                o += (size_t)al;
                done = 1;
            }
            in_sec = (strncmp(q, "[rosalina]", 10) == 0 &&
                      (qlen == 10 || q[10] == ' ' || q[10] == '\t' || q[10] == ';'));
            if (in_sec)
                sec_seen = 1;
            if (o + ll >= sizeof out)
                return false;
            memcpy(out + o, ls, ll);
            o += ll;
            continue;
        }
        if (in_sec && !done && qlen >= 21 &&
            strncmp(q, "plugin_loader_enabled", 21) == 0) {
            const char *r = q + 21;

            while (*r == ' ' || *r == '\t')
                ++r;
            if (*r == '=') {
                char add[48];
                int  al = snprintf(add, sizeof add, "plugin_loader_enabled = %d%s", on, eol);

                if (o + (size_t)al >= sizeof out)
                    return false;
                memcpy(out + o, add, (size_t)al);
                o += (size_t)al;
                done = 1;
                continue;
            }
        }
        if (o + ll >= sizeof out)
            return false;
        memcpy(out + o, ls, ll);
        o += ll;
    }
    if (!done) {
        char add[80];
        int  al;

        if (in_sec || sec_seen)
            al = snprintf(add, sizeof add, "%splugin_loader_enabled = %d\n",
                          (o > 0 && out[o - 1] != '\n') ? "\n" : "", on);
        else
            al = snprintf(add, sizeof add, "\n[rosalina]\nplugin_loader_enabled = %d\n", on);
        if (o + (size_t)al >= sizeof out)
            return false;
        memcpy(out + o, add, (size_t)al);
        o += (size_t)al;
    }

    {
        const char *tmp = "sdmc:/luma/config.ini.tmp";
        FILE *tf = fopen(tmp, "wb");

        if (tf) {
            fwrite(out, 1, o, tf);
            fclose(tf);
            remove(LUMA_CFG);
            if (rename(tmp, LUMA_CFG) == 0)
                return true;
            remove(tmp);
        }
        f = fopen(LUMA_CFG, "wb");
        if (!f)
            return false;
        fwrite(out, 1, o, f);
        fclose(f);
        return true;
    }
}

/* 扫两级：plugins/ 下的文件（全局）+ plugins/<TID>/ 下的文件（按游戏）。 */
static void scan_plugins(void)
{
    DIR *d;
    struct dirent *e;

    g_n = 0;
    g_loader   = luma_loader_read();
    g_def_kind = default_kind();
    d = opendir(PLUG_DIR);
    if (!d) {
        if (g_sel > 2)
            g_sel = 0;
        return;
    }

    while ((e = readdir(d)) != NULL && g_n < PLUG_MAX) {
        char rel[PLUG_NAME];

        if (e->d_name[0] == '.')          /* . 和 .. 以及隐藏项 */
            continue;

        if (is_plug(e->d_name)) {
            /* 根目录 default.3gx 由两行内置插件代表，不重复列；
             * default.3gx.off（安装内置时把外部旧的改名留档）保留可恢复。 */
            if (!strcmp(e->d_name, "default.3gx"))
                continue;
            add_one(e->d_name, e->d_name, true);
            continue;
        }

        /* 子目录 = Title ID。再扫一层。 */
        {
            DIR *sub;
            char path[96];
            struct dirent *se;

            snprintf(path, sizeof path, "%s/%s", PLUG_DIR, e->d_name);
            sub = opendir(path);
            if (!sub)
                continue;
            while ((se = readdir(sub)) != NULL && g_n < PLUG_MAX) {
                if (se->d_name[0] == '.' || !is_plug(se->d_name))
                    continue;
                snprintf(rel, sizeof rel, "%s/%s", e->d_name, se->d_name);
                /* 显示成 "ABC12345/x.3gx"：用户要能一眼看出这插件
                 * 挂在哪款游戏上，而 Title ID 是他唯一能在别处对上的东西。 */
                snprintf(g_it[g_n].label, sizeof g_it[g_n].label, "%s", rel);
                snprintf(g_it[g_n].rel, sizeof g_it[g_n].rel, "%s", rel);
                g_it[g_n].on     = !ends_with(se->d_name, ".off");
                g_it[g_n].global = false;
                g_n++;
            }
            closedir(sub);
        }
    }
    closedir(d);

    if (g_sel >= 3 + g_n)
        g_sel = 3 + g_n - 1;
}

/* 切 Luma 加载器开关（写 config.ini；重启生效）。 */
static void toggle_loader(void)
{
    int cur = luma_loader_read();

    if (cur < 0) {
        snprintf(g_msg, sizeof g_msg, "%s", S(S1045));
        app_status_set("%s", g_msg);
        return;
    }
    if (!luma_loader_write(cur ? 0 : 1)) {
        snprintf(g_msg, sizeof g_msg, "%s", S(S1045));
        app_status_set("%s", g_msg);
        return;
    }
    g_loader = luma_loader_read();
    snprintf(g_msg, sizeof g_msg, "%s", g_loader ? S(S1043) : S(S1044));
    app_status_set("%s", g_msg);
    app_note("plugins: luma plugin_loader_enabled=%d", g_loader);
}

/* 内置插件：0=AI操控员 1=翻译插件（两者都内嵌）。Luma 的 default.3gx
 * 只有一个槽 —— 启用一个会顶掉另一个：这就是"并行但不共存"的约束，
 * 状态文字里直接说清楚，不靠用户猜。 */
static const char *builtin_name(int b) { return b ? "翻译插件" : "AI 操控员"; }

static void install_builtin(int b)
{
    const uint8_t *blob = b ? plugin_translate_3gx : plugin_agent_3gx;
    size_t         sz   = b ? PLUGIN_TRANSLATE_3GX_SIZE : PLUGIN_AGENT_3GX_SIZE;
    FILE  *f;
    size_t w;
    bool   moved = false;

    util_mkdirs("sdmc:/luma/plugins");
    util_mkdirs("sdmc:/3ds/aiconsole");

    /* 现有 default.3gx 是外部插件（不是两个内置之一）→ 改名 .off 保留，不硬删 */
    if (g_def_kind == 0) {
        if (file_exists(AGENT_BACKUP)) {
            snprintf(g_msg, sizeof g_msg, "%s", S(S1050));
            app_status_set("%s", g_msg);
            return;
        }
        if (rename(AGENT_PATH, AGENT_BACKUP) != 0) {
            snprintf(g_msg, sizeof g_msg, "%s", S(S0886));
            app_status_set("%s", g_msg);
            return;
        }
        moved = true;
    }

    f = fopen(AGENT_PATH, "wb");
    if (!f) {
        snprintf(g_msg, sizeof g_msg, "%s", S(S1047));
        app_status_set("%s", g_msg);
        return;
    }
    w = fwrite(blob, 1, sz, f);
    fclose(f);
    if (w != sz) {
        snprintf(g_msg, sizeof g_msg, "%s", S(S1047));
        app_status_set("%s", g_msg);
        return;
    }

    if (b == 0 && !file_exists(AGENT_TASK)) {
        f = fopen(AGENT_TASK, "wb");
        if (f) {
            static const char sample[] =
                "把主菜单选中的光标向右移动一格，完成后结束。\n";
            fwrite(sample, 1, sizeof sample - 1, f);
            fclose(f);
        }
    }

    if (luma_loader_read() == 0)
        luma_loader_write(1);

    scan_plugins();
    snprintf(g_msg, sizeof g_msg, "%s", moved ? S(S1048) : S(S1046));
    app_status_set("%s", g_msg);
    app_note("plugins: installed builtin %s (%u B)%s", builtin_name(b),
             (unsigned)sz, moved ? " old->off" : "");
}

static void remove_builtin(int b)
{
    if (g_def_kind != b + 1)
        return;
    if (remove(AGENT_PATH) != 0) {
        snprintf(g_msg, sizeof g_msg, "%s", S(S1047));
        app_status_set("%s", g_msg);
        return;
    }
    scan_plugins();
    snprintf(g_msg, sizeof g_msg, "%s", S(S1051));
    app_status_set("%s", g_msg);
    app_note("plugins: removed builtin %s", builtin_name(b));
}

/* ---- AI 操控员设置（agent.ini + agent_task.txt）------------------------
 * 与翻译插件的 plugin.ini 完全分开 —— 两个插件的设置不共用文件，不会冲突。 */
static void agent_cfg_load(void)
{
    FILE *f;
    char  line[256];

    snprintf(g_a_model, sizeof g_a_model, "deepseek-flash");
    snprintf(g_a_base,  sizeof g_a_base,  "https://api.deepseek.com");
    g_a_boot = 1;
    f = fopen(AGENT_INI, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *s = line, *eq, *e;

            while (*s == ' ' || *s == '\t') ++s;
            if (*s == '#' || *s == '\n' || *s == '\r' || !*s) continue;
            eq = strchr(s, '=');
            if (!eq) continue;
            *eq = '\0';
            e = eq + 1 + strlen(eq + 1);
            while (e > eq + 1 && (e[-1] == '\n' || e[-1] == '\r' ||
                                  e[-1] == ' ' || e[-1] == '\t'))
                *--e = '\0';
            if (!strcmp(s, "model") && eq[1])
                snprintf(g_a_model, sizeof g_a_model, "%s", eq + 1);
            else if (!strcmp(s, "base") && eq[1])
                snprintf(g_a_base, sizeof g_a_base, "%s", eq + 1);
            else if (!strcmp(s, "autostart"))
                g_a_boot = (eq[1] != '0');
        }
        fclose(f);
    }
    g_a_task[0] = '\0';
    f = fopen(AGENT_TASK, "rb");
    if (f) {
        size_t n = fread(g_a_task, 1, sizeof g_a_task - 1, f);
        g_a_task[n] = '\0';
        fclose(f);
        while (n > 0 && (g_a_task[n - 1] == '\n' || g_a_task[n - 1] == '\r' ||
                         g_a_task[n - 1] == ' ' || g_a_task[n - 1] == '\t'))
            g_a_task[--n] = '\0';
    }
    if (!g_a_task[0])
        snprintf(g_a_task, sizeof g_a_task,
                 "把主菜单选中的光标向右移动一格，完成后结束。");
}

static void agent_cfg_save(void)
{
    FILE *f = fopen(AGENT_INI, "w");

    if (f) {
        fprintf(f, "# AI 操控员设置（在 更多→插件→AI 操控员→设置 里改）\n");
        fprintf(f, "model=%s\n", g_a_model);
        fprintf(f, "base=%s\n", g_a_base);
        fprintf(f, "autostart=%d\n", g_a_boot);
        fclose(f);
    }
    f = fopen(AGENT_TASK, "wb");
    if (f) {
        fwrite(g_a_task, 1, strlen(g_a_task), f);
        fputc('\n', f);
        fclose(f);
    }
    snprintf(g_msg, sizeof g_msg, "%s", S(S1056));
    app_status_set("%s", g_msg);
    app_note("plugins: saved agent.ini model=%s base=%s autostart=%d",
             g_a_model, g_a_base, g_a_boot);
}

/* ★ 2026-12-27：开机自启动。开 = 把内置 agent.3gx 铺到 luma/plugins/default.3gx
 * （Luma 每个 title 启动都挂它）并开加载器；关 = 删掉 default.3gx，
 * 以后开机/进游戏都不会再挂载这个插件（AIConsole 里内嵌着文件，随时可再开）。
 * 与插件详情页的「全局启用」是同一个文件开关，这里只是把它搬到设置页里。 */
static void agent_boot_apply(void)
{
    if (g_a_boot) {
        if (g_def_kind != 1)
            install_builtin(0);
        else if (luma_loader_read() == 0)
            luma_loader_write(1);
    } else if (g_def_kind == 1) {
        if (remove(AGENT_PATH) == 0)
            scan_plugins();
    }
    app_note("plugins: agent autostart=%d def_kind=%d", g_a_boot, g_def_kind);
}

/* ---- plugin.ini 读写（翻译插件的设置；与 AI 操控员的 agent.ini 分开）----
 *
 * 格式是极简 key=value（一行一个，# 开头是注释）—— 插件里没有 JSON
 * 解析器，也不该为了六个字段引一个。 */

static void pc_clamp(void)
{
    if (g_pc.screen < 0 || g_pc.screen > 1)        g_pc.screen = 0;
    if (g_pc.anchor < 0 || g_pc.anchor > 8)        g_pc.anchor = 6;
    if (g_pc.cols < 10) g_pc.cols = 10;
    if (g_pc.cols > 50) g_pc.cols = 50;
    if (g_pc.rows < 2)  g_pc.rows = 2;
    if (g_pc.rows > 16) g_pc.rows = 16;
    if (g_pc.opacity < 0 || g_pc.opacity > 3)      g_pc.opacity = 2;
    if (g_pc.trigger < 0 || g_pc.trigger > 7)      g_pc.trigger = 0;
    g_pc.beta_pause = g_pc.beta_pause ? 1 : 0;
}

static void pc_defaults(void)
{
    g_pc.screen = 0;
    g_pc.anchor = 6;          /* 左下 */
    g_pc.cols   = 34;
    g_pc.rows   = 7;
    g_pc.opacity = 2;
    g_pc.trigger = 0;         /* L+R+SELECT */
    g_pc.beta_pause = 0;
}

static void pc_load(void)
{
    FILE *f;
    char  line[128];

    pc_defaults();
    f = fopen(PLUG_INI, "r");
    if (!f) {
        pc_clamp();
        return;
    }

    while (fgets(line, sizeof line, f)) {
        char *eq, *v;
        int   n;

        if (line[0] == '#' || line[0] == '\n')
            continue;
        eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        v = eq + 1;
        n = (int)strlen(v);
        while (n > 0 && (v[n - 1] == '\n' || v[n - 1] == '\r' || v[n - 1] == ' '))
            v[--n] = '\0';

        if (!strcmp(line, "screen"))            g_pc.screen = !strcmp(v, "top");
        else if (!strcmp(line, "anchor")) {
            for (int i = 0; i < 9; ++i)
                if (!strcmp(v, k_anchor[i]))
                    g_pc.anchor = i;
        }
        else if (!strcmp(line, "cols"))         g_pc.cols = atoi(v);
        else if (!strcmp(line, "rows"))         g_pc.rows = atoi(v);
        else if (!strcmp(line, "opacity"))      g_pc.opacity = atoi(v);
        else if (!strcmp(line, "trigger"))      g_pc.trigger = atoi(v);
        else if (!strcmp(line, "beta_pause"))   g_pc.beta_pause = atoi(v);
    }
    fclose(f);
    pc_clamp();
}

static void pc_save(void)
{
    FILE *f = fopen(PLUG_INI, "w");

    if (!f) {
        snprintf(g_msg, sizeof g_msg, "设置写不进去（卡只读？）");
        app_status_set("%s", g_msg);
        return;
    }
    fprintf(f, "# AIConsole 翻译插件设置（在 更多→插件→翻译插件→设置 里改）\n");
    fprintf(f, "screen=%s\n",     g_pc.screen ? "top" : "bottom");
    fprintf(f, "anchor=%s\n",     k_anchor[g_pc.anchor]);
    fprintf(f, "cols=%d\n",       g_pc.cols);
    fprintf(f, "rows=%d\n",       g_pc.rows);
    fprintf(f, "opacity=%d\n",    g_pc.opacity);
    fprintf(f, "trigger=%d\n",    g_pc.trigger);
    fprintf(f, "beta_pause=%d\n", g_pc.beta_pause);
    fclose(f);
    snprintf(g_msg, sizeof g_msg, "已保存，进游戏生效");
    app_status_set("%s", g_msg);
    app_note("plugins: saved %s", PLUG_INI);
}

static void plugins_enter(void)
{
    g_sel  = 0;
    g_row  = 0;
    g_mode = PM_LIST;
    g_msg[0] = '\0';
    scan_plugins();
    keystore_load();        /* 「用哪把 Key」那一行要用它 */
    app_note("plugins: scanned %d item(s), %d key(s)", g_n, keystore_count());
}

/* 启用/禁用：改名。这是**唯一**改文件的地方，而且是可逆的。
 *
 * 失败也要说清楚是哪个文件、为什么（文件被占用 / 目录不可写），
 * 否则用户只会看到"按了没反应"。 */
static void toggle(void)
{
    char from[128], to[128];
    int  pi = g_sel - 3;        /* 列表前三行是加载器 + 两个内置插件 */

    if (pi < 0 || pi >= g_n)
        return;

    snprintf(from, sizeof from, "%s/%s", PLUG_DIR, g_it[pi].rel);
    if (g_it[pi].on) {
        /* 启用 → 禁用：加 .off */
        snprintf(to, sizeof to, "%s.off", from);
    } else {
        /* 禁用 → 启用：去掉 .off */
        size_t n = strlen(from);
        snprintf(to, sizeof to, "%.*s", (int)(n - 4), from);
        /* 目标占着（比如 default.3gx 和另一个旧的 default.3gx.off 同时在）：
         * 直接 rename 会盖掉正在用的那个，先拒并说清。 */
        if (file_exists(to)) {
            snprintf(g_msg, sizeof g_msg, "%s", S(S1050));
            app_status_set("%s", g_msg);
            return;
        }
    }

    if (rename(from, to) != 0) {
        snprintf(g_msg, sizeof g_msg, "%s", S(S0886));
        app_status_set("%s", g_msg);
        app_note("plugins: rename failed %s", from);
        return;
    }

    app_note("plugins: %s -> %s", from, to);
    scan_plugins();
    app_status_set("%s", S(S0887));
}

/* ---- 绘制 ------------------------------------------------------------ */

/* 一行"卡片"：面板底 + 边框 + 里面一行字。
 *
 * 为什么不用 w_line 直接排：用户明确要求"要做成卡片状"。w_line 只画字，
 * 行与行之间没有边界，一屏七行看起来是一坨文字；有了卡片的边框和底色，
 * 每一行是一个可点的对象，选中态也有地方体现（边框换成强调色）。
 *
 * 返回下一行的 y。 */
static float card(float x, float y, float w, const char *text, bool sel, RColor fg)
{
    Rect r;
    const float h = 18.0f;

    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    r.z = 0.0f;

    /* ★★ 2026-11-14 性能：**只给选中行**画整块面板。
     *
     * w_panel 是软件填充矩形（r_rect + r_frame_rect）。一屏 9 行全画，
     * 每帧约 5 万次像素写，在 268MHz 的 3DS 上就是"这一页非常卡"——
     * 用户实测反馈。未选中行只画一条下边线当分隔，视觉上仍是分行的卡片，
     * 代价从 5 万次降到 5 千次量级。 */
    if (sel) {
        w_panel(&r, w_c(C_SLOT_PANEL), w_c(C_SLOT_ACCENT));
    } else {
        w_hr(x, y + h, w, w_c(C_SLOT_LINE));
    }

    w_line(x + 8.0f, y + 0.0f, w - 16.0f, text, fg);
    return y + h + 2.0f;
}

static void render_top(void)
{
    /* 说明 / 安装教程**显示在上屏**。
     *
     * 为什么：Rosalina 菜单（L + 下 + SELECT）是弹在**下屏**的，而安装教程
     * 讲的正是"进 Rosalina 打开 Plugin Loader"。如果教程自己也占着下屏，
     * 用户就得先记住步骤再切过去 —— 放在上屏才能一边看一边操作。 */
    if (g_mode == PM_HELP || g_mode == PM_INSTALL) {
        const char *const *lines = (g_mode == PM_HELP)
                                   ? (g_help_which ? k_help_agent : k_help)
                                   : k_install;
        float y = (float)W_TOP_CONTENT_Y;

        for (int i = 0; lines[i] && y < 190.0f; ++i)
            y = w_line((float)W_TOP_MARGIN, y, (float)W_TOP_USABLE,
                       lines[i], w_c(C_SLOT_FG));

        w_top_footer(app_status(), "B 返回");
        return;
    }

    w_top_header(S(S0881), NULL);   /* 2026-12-27：顶屏 400 宽；w_bot_header 只铺 320 —— 色带缺一块 */

    /* 顶屏放"为什么需要 Rosalina"这一句 —— 它是这一页唯一会让用户
     * 困惑的地方：文件明明启用了，进游戏却没反应。 */
    /* 用 w_wrap：这句英文 99 字符 ≈ 792px，单行会被右边缘裁掉；
     * 中文只有 40 字放得下 —— 这类"只有英文溢出"的地方，
     * 中文模式下永远发现不了。 */
    w_wrap((float)W_TOP_MARGIN, (float)W_TOP_CONTENT_Y,
           (float)W_TOP_USABLE, S(S0884), w_c(C_SLOT_FG), TEXT_LINE_H);

    w_top_footer(app_status(), S(S0885));
}

static void render_list(float x, float w, float y)
{
    char line[96];

    /* 第 0 行：Luma 插件加载器开关（写 luma/config.ini，重启生效） */
    if (g_loader == 1)
        snprintf(line, sizeof line, "%s", S(S1038));
    else if (g_loader == 0)
        snprintf(line, sizeof line, "%s", S(S1039));
    else
        snprintf(line, sizeof line, "%s", S(S1040));
    y = card(x, y, w, line, g_sel == 0, g_sel == 0 ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));

    /* 第 1、2 行：两个内置插件（A 进详情 → 安装/删除/设置） */
    snprintf(line, sizeof line, "%s", S(g_def_kind == 1 ? S1052 : S1053));
    y = card(x, y, w, line, g_sel == 1, g_sel == 1 ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));
    snprintf(line, sizeof line, "%s", S(g_def_kind == 2 ? S1054 : S1055));
    y = card(x, y, w, line, g_sel == 2, g_sel == 2 ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));

    /* 其余是 luma/plugins 下的外部文件（状态放最前面，一列对齐好扫） */
    for (int i = 0; i < g_n; ++i) {
        snprintf(line, sizeof line, "[%s] %s", g_it[i].on ? "ON " : "OFF",
                 g_it[i].label);
        y = card(x, y, w, line, g_sel == i + 3,
                 g_sel == i + 3 ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));
    }
    if (g_n == 0)
        w_line(x, y, w, S(S0882), w_c(C_SLOT_MUTED));
}

static void render_detail(float x, float w, float y)
{
    const char *rows[DETAIL_ROWS];
    char        buf[64];
    int         pi = g_sel - 3;

    if (pi < 0 || pi >= g_n)
        return;
    snprintf(buf, sizeof buf, "启用状态    %s", g_it[pi].on ? "ON" : "OFF");
    rows[0] = buf;
    rows[1] = "设置        >";
    rows[2] = "说明        >";
    rows[3] = "安装教程    >";

    /* 标题：告诉用户当前在改哪个插件 */
    y = w_line(x, y, w, g_it[pi].label, w_c(C_SLOT_MUTED));
    y += 6.0f;

    for (int i = 0; i < DETAIL_ROWS; ++i)
        y = card(x, y, w, rows[i], i == g_row,
                 i == g_row ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));
}

static void render_cfg(float x, float w, float y)
{
    char        buf[CFG_ROWS][64];
    const KeyEntry *e = keystore_active();
    int         i;

    /* 第 0、1 行是"用哪把 Key / 模型"。
     * 为什么模型是只读：模型名跟着 Key 条目走（KeyEntry.model），
     * 换 Key 自然换模型；单独改模型会写进条目、和 App 的 Key 管理打架。 */
    if (e) {
        snprintf(buf[0], 64, "Key   %s", e->name);
        snprintf(buf[1], 64, "模型  %s", e->model[0] ? e->model : "(默认)");
    } else {
        snprintf(buf[0], 64, "Key   (没有已添加的)");
        snprintf(buf[1], 64, "模型  —");
    }

    snprintf(buf[2], 64, "显示屏    %s", k_screen_cn[g_pc.screen]);
    snprintf(buf[3], 64, "位置      %s", k_anchor_cn[g_pc.anchor]);
    snprintf(buf[4], 64, "宽度      %d 列", g_pc.cols);
    snprintf(buf[5], 64, "高度      %d 行", g_pc.rows);
    snprintf(buf[6], 64, "背板深浅  %d", g_pc.opacity);
    snprintf(buf[7], 64, "触发键    %s", k_trigger[g_pc.trigger]);
    snprintf(buf[8], 64, "暂停游戏  %s", g_pc.beta_pause ? "开(Beta)" : "关");

    y = w_line(x, y, w, "←/→ 改，A 保存，B 放弃", w_c(C_SLOT_MUTED));
    y += 6.0f;

    for (i = 0; i < CFG_ROWS; ++i) {
        if (y > 190.0f)
            break;
        y = card(x, y, w, buf[i], i == g_row,
                 i == g_row ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));
    }
}

static void render_bdetail(float x, float w, float y)
{
    char        b[96];
    const char *rows[3];
    int         act = (g_def_kind == g_bplug + 1);

    y = w_line(x, y, w, builtin_name(g_bplug), w_c(C_SLOT_MUTED));
    y += 6.0f;
    snprintf(b, sizeof b, "全局启用   %s",
             act ? "已启用（A 停用并删除）" : "未启用（A 安装）");
    rows[0] = b;
    rows[1] = "设置        >";
    rows[2] = "说明        >";
    for (int i = 0; i < 3; ++i)
        y = card(x, y, w, rows[i], i == g_row,
                 i == g_row ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));
}

static void render_acfg(float x, float w, float y)
{
    char        b[4][128];
    const char *rows[4];

    snprintf(b[0], sizeof b[0], "模型   %s", g_a_model);
    snprintf(b[1], sizeof b[1], "接口   %.40s", g_a_base);
    snprintf(b[2], sizeof b[2], "任务   %.36s", g_a_task[0] ? g_a_task : "(空)");
    snprintf(b[3], sizeof b[3], "开机自启动   %s", g_a_boot ? "开" : "关");
    rows[0] = b[0];
    rows[1] = b[1];
    rows[2] = b[2];
    rows[3] = b[3];

    y = w_line(x, y, w, "A 改/切，B 返回（改完即保存）", w_c(C_SLOT_MUTED));
    y += 6.0f;
    for (int i = 0; i < ACFG_ROWS; ++i)
        y = card(x, y, w, rows[i], i == g_row,
                 i == g_row ? w_c(C_SLOT_OK) : w_c(C_SLOT_FG));
}

static void render_bottom(void)
{
    float y = (float)W_BOT_CONTENT_Y;
    const float x = (float)W_BOT_MARGIN;
    const float w = (float)W_BOT_USABLE;

    /* 自绘键盘开着：整屏交给它（同 sc_keyedit 的做法） */
    if (dockui_edit_active() || dockui_ime_active()) {
        dockui_render_ime();
        return;
    }

    /* 说明 / 安装教程的正文在**上屏**，下屏只留一句"看上面"，
     * 免得用户在下屏找内容。 */
    if (g_mode == PM_HELP || g_mode == PM_INSTALL) {
        w_bot_header(S(S0881));
        w_line(x, y, w, "内容在上屏 ↑", w_c(C_SLOT_MUTED));
        w_bot_footer("B 返回");
        return;
    }

    w_bot_header(S(S0881));

    switch (g_mode) {
    case PM_DETAIL:
        if (g_n > 0) render_detail(x, w, y);
        break;
    case PM_CFG:
        render_cfg(x, w, y);
        break;
    case PM_BDET:
        render_bdetail(x, w, y);
        break;
    case PM_ACFG:
        render_acfg(x, w, y);
        break;
    default:
        render_list(x, w, y);
        break;
    }

    if (g_msg[0])
        w_line(x, 196.0f, w, g_msg, w_c(C_SLOT_WARN_DK));

    w_bot_footer(S(S0883));
}

/* ---- 输入 ------------------------------------------------------------ */

static void handle_list(u32 down)
{
    int total = 3 + g_n;

    if (down & KEY_UP) {
        if (g_sel > 0) --g_sel;
        return;
    }
    if (down & KEY_DOWN) {
        if (g_sel + 1 < total) ++g_sel;
        return;
    }
    if (down & KEY_A) {
        if (g_sel == 0) {            /* Luma 加载器开关 */
            toggle_loader();
            return;
        }
        if (g_sel == 1 || g_sel == 2) {  /* 内置插件：进详情 */
            g_bplug = g_sel - 1;
            g_mode  = PM_BDET;
            g_row   = 0;
            g_msg[0] = '\0';
            return;
        }
        if (g_sel - 3 < g_n) {
            g_mode = PM_DETAIL;      /* 外部文件：进子页 */
            g_row  = 0;
            g_msg[0] = '\0';
        }
        return;
    }
}

static void handle_detail(u32 down)
{
    if (down & KEY_UP)   { if (g_row > 0) --g_row; return; }
    if (down & KEY_DOWN) { if (g_row + 1 < DETAIL_ROWS) ++g_row; return; }
    if (!(down & KEY_A))  return;

    switch (g_row) {
    case 0:                       /* 启用/禁用 */
        toggle();
        break;
    case 1:                       /* 设置（翻译 plugin.ini） */
        g_cfg_bdet = false;
        pc_load();
        g_mode = PM_CFG;
        g_row  = 0;
        break;
    case 2:
        g_help_which = 0;
        g_mode = PM_HELP;
        break;
    case 3:
        g_mode = PM_INSTALL;
        break;
    default:
        break;
    }
}

/* ---- 内置插件详情（3 行：启用状态 / 设置 / 说明） ---- */
static void handle_bdet(u32 down)
{
    if (down & KEY_UP)   { if (g_row > 0) --g_row; return; }
    if (down & KEY_DOWN) { if (g_row + 1 < 3) ++g_row; return; }
    if (!(down & KEY_A))  return;

    switch (g_row) {
    case 0:
        if (g_def_kind == g_bplug + 1)
            remove_builtin(g_bplug);
        else
            install_builtin(g_bplug);
        break;
    case 1:
        if (g_bplug == 0) {
            agent_cfg_load();
            g_mode = PM_ACFG;
            g_row  = 0;
        } else {
            g_cfg_bdet = true;
            pc_load();
            g_mode = PM_CFG;
            g_row  = 0;
        }
        break;
    case 2:
        g_help_which = (g_bplug == 0);
        g_mode = PM_HELP;
        break;
    default:
        break;
    }
}

/* ---- AI 操控员设置：编辑缓冲 + 自绘键盘 ---- */
static void aedit_begin(int row)
{
    const char *title = "";

    switch (row) {
    case 0: title = "模型";     break;
    case 1: title = "接口地址"; break;
    case 2: title = "任务";     break;
    default: return;
    }
    /* 从字段拷进临时缓冲：B 取消时原值不动 */
    snprintf(g_ebuf, sizeof g_ebuf, "%s", row == 0 ? g_a_model :
             row == 1 ? g_a_base : g_a_task);
    if (!dockui_edit_open(g_ebuf, sizeof g_ebuf, title)) {
        app_status_set(S(S0403));
        return;
    }
    g_edit_row = row;
}

static void aedit_apply(void)
{
    int row = g_edit_row;

    g_edit_row = -1;
    dockui_edit_close();
    switch (row) {
    case 0: snprintf(g_a_model, sizeof g_a_model, "%s", g_ebuf); break;
    case 1: snprintf(g_a_base,  sizeof g_a_base,  "%s", g_ebuf); break;
    case 2: snprintf(g_a_task,  sizeof g_a_task,  "%s", g_ebuf); break;
    default: return;
    }
    agent_cfg_save();
}

static void handle_acfg(u32 down)
{
    if (down & KEY_UP)   { if (g_row > 0) --g_row; return; }
    if (down & KEY_DOWN) { if (g_row + 1 < ACFG_ROWS) ++g_row; return; }
    if (down & KEY_A) {
        if (g_row == 3) {              /* 开机自启动：A 直接切换，不弹键盘 */
            g_a_boot = !g_a_boot;
            agent_boot_apply();
            agent_cfg_save();
            app_status_set("开机自启动：%s", g_a_boot ? "开" : "关");
            return;
        }
        aedit_begin(g_row);
    }
}

static void handle_cfg(u32 down)
{
    int d = 0;

    if (down & KEY_LEFT)  d = -1;
    if (down & KEY_RIGHT) d = +1;

    if (down & KEY_DOWN) { if (g_row + 1 < CFG_ROWS) ++g_row; return; }
    if (down & KEY_UP)   { if (g_row > 0) --g_row; return; }

    if (d != 0) {
        switch (g_row) {
        case 0: {                       /* 用哪把 Key：在已添加的 Key 之间切 */
            int n = keystore_count();

            if (n > 0) {
                int cur = -1;

                for (int i = 0; i < n; ++i) {
                    const KeyEntry *e = keystore_at(i);

                    if (e && !strcmp(e->name, keystore_active_name()))
                        cur = i;
                }
                cur = (cur < 0) ? 0 : (cur + (d > 0 ? 1 : n - 1)) % n;
                {
                    const KeyEntry *e = keystore_at(cur);

                    if (e && keystore_set_active(e->name)) {
                        snprintf(g_msg, sizeof g_msg, "已切到 %s", e->name);
                        app_status_set("%s", g_msg);
                    }
                }
            }
            break;
        }
        case 1: break;                  /* 模型只读：它跟着 Key 条目走 */
        case 2: g_pc.screen ^= 1; break;
        case 3: g_pc.anchor = (g_pc.anchor + (d > 0 ? 1 : 8)) % 9; break;
        case 4: g_pc.cols += d * 2; break;
        case 5: g_pc.rows += d; break;
        case 6: g_pc.opacity += d; break;
        case 7: g_pc.trigger = (g_pc.trigger + (d > 0 ? 1 : 7)) % 8; break;
        case 8: g_pc.beta_pause = !g_pc.beta_pause; break;
        default: break;
        }
        pc_clamp();
        return;
    }

    if (down & KEY_A) {
        pc_save();
        g_mode = g_cfg_bdet ? PM_BDET : PM_DETAIL;
        g_row  = 1;
    }
}

static void plugins_handle(u32 down, u32 held)
{
    (void)held;

    /* 自绘键盘开着：整屏归它（SELECT 完成、B 取消、其余喂 IME） */
    if (dockui_edit_active()) {
        int tx, ty;

        if (down & KEY_SELECT) {
            aedit_apply();
            return;
        }
        if (down & KEY_B) {
            g_edit_row = -1;
            dockui_edit_close();
            app_status_set(S(S0134));
            return;
        }
        if (app_touch_down(&tx, &ty)) {
            dockui_ime_touch(tx, ty);
            return;
        }
        dockui_ime_keys(down);
        return;
    }

    if (down & KEY_B) {
        switch (g_mode) {
        case PM_LIST:
            app_pop();
            return;
        case PM_CFG:
            g_mode = g_cfg_bdet ? PM_BDET : PM_DETAIL;
            g_row  = 1;
            return;
        case PM_ACFG:
            g_mode = PM_BDET;
            g_row  = 1;
            return;
        case PM_DETAIL:
        case PM_BDET:
            g_mode = PM_LIST;
            g_row  = 0;
            return;
        default:
            g_mode = PM_LIST;
            g_row  = 0;
            return;
        }
    }

    if (down & KEY_X) {
        if (g_mode == PM_LIST)
            toggle_loader();
        return;
    }

    if (down & KEY_Y) {
        if (g_mode == PM_LIST) {
            g_msg[0] = '\0';
            scan_plugins();
            app_status_set("%s", S(S0887));
        }
        return;
    }

    switch (g_mode) {
    case PM_DETAIL:  handle_detail(down); break;
    case PM_BDET:    handle_bdet(down);   break;
    case PM_CFG:     handle_cfg(down);    break;
    case PM_ACFG:    handle_acfg(down);   break;
    case PM_HELP:
    case PM_INSTALL:
        break;
    default:         handle_list(down);   break;
    }
}

const Screen g_screen_plugins = {
    .id            = SCREEN_PLUGINS,
    .name          = "SCREEN_PLUGINS",
    .enter         = plugins_enter,
    .leave         = NULL,
    .render_top    = render_top,
    .render_bottom = render_bottom,
    .handle        = plugins_handle,
};
