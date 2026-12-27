/*
 * main.c —— 3gx 插件「AI 操控员」（AI Operator）
 *
 * 干什么：在游戏/主菜单里按 **L + R + SELECT** 开关 AI 操控。
 *   运行时循环：抓上/下屏截图 → 发给带视觉的模型（默认 deepseek-flash）
 *               → 模型回 {"say":"...","keys":["DOWN","A"]}
 *               → 通过 HID 共享内存把按键注入当前进程（游戏/主菜单）
 *               → 下一轮再截图（闭环）。
 *
 * 三个来源（都是真机踩出来的，改之前看 plugin/translate/NOTES-3gx.md）：
 *   ① 入口/线程/TLS：boot.s + thread_tls()，照抄翻译插件（已验证）。
 *   ② 截屏：lcd_visible()/lcd_grab()（物理镜像读 LCD 寄存器，不碰 gsp）。
 *   ③ 注入按键：拿 hid:USER 的共享内存 memhandle（HIDUSER_GetHandles cmd 0xA），
 *      用 mappableAlloc(0x1000) 映射成 RW，然后往 8 个 pad 槽的「按住键」字段
 *      OR 进按键（CTRPluginFramework Controller::InjectKey 的同一做法：
 *      hidSharedMem[10 + i*4]，i=0..7；libctru hidScanInput 读的就是
 *      hidSharedMem[10 + Id*4]）。
 *
 * 任务文本：sdmc:/3ds/aiconsole/agent_task.txt（UTF-8，纯文本）
 * 日志：    sdmc:/3ds/aiconsole/agent.log
 * 钥匙：    sdmc:/3ds/aiconsole/key.txt（和主程序共用）
 * 设置（agent.ini，由 App「插件 → AI 操控员 → 设置」写）：model= / base=
 */

#include <3ds.h>
#include <3ds/allocator/mappable.h>
#include <reent.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <curl/curl.h>

#include "lcd.h"
#include "png.h"
#include "overlay.h"

/* crt0 被拿掉，libctru 需要这三个符号（见 translate main.c 的说明） */
void *__service_ptr = NULL;
u32   __system_runflags = 0;
u32   __apt_appid = 0;

#define KEY_PATH   "sdmc:/3ds/aiconsole/key.txt"
#define INI_PATH   "sdmc:/3ds/aiconsole/agent.ini"   /* 独立设置文件（不再和翻译插件共用 plugin.ini） */
#define TASK_PATH  "sdmc:/3ds/aiconsole/agent_task.txt"
#define LOG_PATH   "sdmc:/3ds/aiconsole/agent.log"

/* 2026-12-27：热键不再是"直接开关 AI"，而是**呼出/收起整屏面板**（见 worker 上方）。
 * 默认 L+R+SELECT，可在 agent.ini 的 hotkey= 里改。 */
static u32  g_hotkey = KEY_L | KEY_R | KEY_SELECT;
static bool g_panel;            /* 面板开着 */
static int  g_sel;              /* 面板选中 0..2 */
static bool g_ai_run;           /* AI 操控 开/关 */
static bool g_mirror;           /* 展示上屏 */
static bool g_op_bottom = true; /* 操作下屏（允许注入按键） */
static bool g_open_panel_req;   /* 请求中按了热键 → 中止后开面板 */
static bool g_net_ok, g_hid_ok;
static int  g_step_no;
static char g_last_say[96];

/* ------------------------------------------------------------------ TLS */
/* 拷贝自 translate/main.c：裸 svcCreateThread 的线程要自己填 TLS，
 * 否则第一次 snprintf/fopen/malloc 就 svcBreak。 */
static struct _reent g_reent_store;
static uint32_t      g_tls_block[16];

static void thread_tls(void)
{
    uint32_t *tp = NULL;

    __asm__ volatile ("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));

    if (!tp || (uintptr_t)tp < 0x00100000u) {
        tp = g_tls_block;
        __asm__ volatile ("mcr p15, 0, %0, c13, c0, 3" :: "r"(tp) : "memory");
    }

    tp[0] = 0x21545624u;
    tp[1] = 0u;
    tp[2] = (uint32_t)&g_reent_store;
    tp[3] = 0xFFFFFFF8u;
    ((unsigned char *)tp)[24] = 0;

    tp[4] = 0u;
    _REENT_INIT_PTR(&g_reent_store);
}

/* ------------------------------------------------------------------ 日志 */
static void alog(const char *fmt, ...)
{
    char    line[256];
    va_list ap;
    FILE   *f;

    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);

    f = fopen(LOG_PATH, "a");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    if (ftell(f) > 12000) {
        fclose(f);
        f = fopen(LOG_PATH, "w");
        if (!f)
            return;
    }
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
}

/* ------------------------------------------------------------------ 静态缓冲 */
/* 全部静态：插件堆不大，这几块一次到位，运行期除了 curl 基本不再要堆。 */
static u8   s_rgb[400 * 240 * 3 + 64];      /* 抓屏 RGB888（288KB） */
static u8   s_png[300 * 1024];              /* PNG 输出 */
static char s_body[800 * 1024];             /* 请求体（提示词 + 两张图的 base64） */
static char s_resp[64 * 1024];              /* 响应 */
static char s_hist[320];                    /* 最近动作摘要，喂给模型当记忆 */
static u32  s_soc_buf[0x100000 / 4] __attribute__((aligned(0x1000))); /* soc 1MB */

static volatile int g_abort_req;            /* curl 回调里检测到热键 → 叫停 */

/* ------------------------------------------------------------------ 文件读取 */
static void ini_get(const char *key, char *out, size_t cap)
{
    FILE *f = fopen(INI_PATH, "r");
    char  line[192];

    out[0] = '\0';
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        char *e;
        char *eq;

        while (*s == ' ' || *s == '\t')
            ++s;
        e = s + strlen(s);
        while (e > s && (e[-1] == '\n' || e[-1] == '\r' ||
                         e[-1] == ' ' || e[-1] == '\t'))
            *--e = '\0';
        if (*s == '\0' || *s == '#')
            continue;
        eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = '\0';
        if (strcmp(s, key) == 0) {
            char *v = eq + 1;

            while (*v == ' ' || *v == '\t')
                ++v;
            snprintf(out, cap, "%.*s", (int)(cap - 1), v);
            break;
        }
    }
    fclose(f);
}

static bool read_key(char *key, size_t cap)
{
    FILE *f = fopen(KEY_PATH, "r");
    char  line[200];

    key[0] = '\0';
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *s = line;
            char *e;
            char *eq;

            while (*s == ' ' || *s == '\t')
                ++s;
            e = s + strlen(s);
            while (e > s && (e[-1] == '\n' || e[-1] == '\r' ||
                             e[-1] == ' ' || e[-1] == '\t'))
                *--e = '\0';
            if (*s == '\0' || *s == '#')
                continue;
            eq = strchr(s, '=');
            if (eq) {
                *eq = '\0';
                if (strcmp(s, "key") == 0) {
                    char *v = eq + 1;

                    while (*v == ' ' || *v == '\t')
                        ++v;
                    snprintf(key, cap, "%.*s", (int)(cap - 1), v);
                    break;
                }
                continue;
            }
            if (strncmp(s, "sk-", 3) == 0) {
                snprintf(key, cap, "%.*s", (int)(cap - 1), s);
                break;
            }
        }
        fclose(f);
    }
    if (!key[0]) {
        char tmp[160];

        ini_get("key", tmp, sizeof tmp);
        if (tmp[0])
            snprintf(key, cap, "%.*s", (int)(cap - 1), tmp);
    }
    return key[0] != '\0';
}

static void read_task(char *out, size_t cap)
{
    FILE  *f = fopen(TASK_PATH, "r");
    size_t n = 0;

    out[0] = '\0';
    if (f) {
        n = fread(out, 1, cap - 1, f);
        fclose(f);
        out[n] = '\0';
    }
    /* 收尾空白 */
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = '\0';
    /* 限制长度（别在 UTF-8 中间劈开） */
    if (n > 600) {
        n = 600;
        while (n > 0 && ((unsigned char)out[n] & 0xC0) == 0x80)
            --n;
        out[n] = '\0';
    }
    if (!out[0])
        snprintf(out, cap, "自己观察当前画面，操作这个界面。");
}

/* ------------------------------------------------------------------ 请求体拼装 */
static size_t b_len;

static bool b_reserve(size_t n)
{
    return b_len + n + 1 <= sizeof s_body;
}

static bool b_addn(const char *s, size_t n)
{
    if (!b_reserve(n))
        return false;
    memcpy(s_body + b_len, s, n);
    b_len += n;
    s_body[b_len] = '\0';
    return true;
}

static bool b_add(const char *s)
{
    return b_addn(s, strlen(s));
}

static bool b_esc(const char *s)
{
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        char          e[8];
        size_t        n = 1;

        if (c == '"')       { e[0] = '\\'; e[1] = '"';  n = 2; }
        else if (c == '\\') { e[0] = '\\'; e[1] = '\\'; n = 2; }
        else if (c == '\n') { e[0] = '\\'; e[1] = 'n';  n = 2; }
        else if (c == '\r') { e[0] = '\\'; e[1] = 'r';  n = 2; }
        else if (c == '\t') { e[0] = '\\'; e[1] = 't';  n = 2; }
        else if (c < 0x20)  { snprintf(e, sizeof e, "\\u%04x", (unsigned)c); n = 6; }
        else                { e[0] = (char)c; n = 1; }
        if (!b_addn(e, n))
            return false;
    }
    return true;
}

static bool b_b64(const u8 *p, size_t n)
{
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_n = ((n + 2) / 3) * 4;
    char  *o;
    size_t i = 0;

    if (!b_reserve(out_n))
        return false;
    o = s_body + b_len;
    while (i + 3 <= n) {
        unsigned v = ((unsigned)p[i] << 16) | ((unsigned)p[i + 1] << 8) | p[i + 2];

        o[0] = T[(v >> 18) & 63];
        o[1] = T[(v >> 12) & 63];
        o[2] = T[(v >> 6) & 63];
        o[3] = T[v & 63];
        o += 4;
        i += 3;
    }
    if (i < n) {
        unsigned v = (unsigned)p[i] << 16;

        if (i + 1 < n)
            v |= (unsigned)p[i + 1] << 8;
        o[0] = T[(v >> 18) & 63];
        o[1] = T[(v >> 12) & 63];
        o[2] = (i + 1 < n) ? T[(v >> 6) & 63] : '=';
        o[3] = '=';
        o += 4;
    }
    b_len += out_n;
    s_body[b_len] = '\0';
    return true;
}

/* 抓一块屏（scr: 0=上屏 400x240, 1=下屏 320x240）→ PNG → base64 追加进 body。
 * 该屏没有画面（FBA=0）时补一张黑图，不跳过：模型要知道"这块屏是黑的"。 */
static bool add_shot(int scr)
{
    LcdFb f;
    int   w = scr ? 320 : 400, h = 240, got = 0;
    size_t pn;

    if (lcd_visible(scr, &f) == 0 && f.w > 0 && f.h > 0 &&
        f.w <= 400 && f.h <= 240 && lcd_grab(&f, 0, 0, f.w, f.h, s_rgb) == 0) {
        w = f.w;
        h = f.h;
        got = 1;
    }
    if (!got)
        memset(s_rgb, 0, (size_t)w * h * 3);

    pn = png_encode_rgb(s_rgb, w, h, s_png, sizeof s_png);
    if (!pn)
        return false;
    return b_b64(s_png, pn);
}

static bool build_body(const char *model, const char *prompt)
{
    b_len = 0;
    if (!b_add("{\"model\":\"") || !b_add(model) ||
        !b_add("\",\"stream\":false,\"max_tokens\":300,\"temperature\":0.1,"
               "\"thinking\":{\"type\":\"disabled\"},"
               "\"messages\":[{\"role\":\"user\",\"content\":["
               "{\"type\":\"text\",\"text\":\""))
        return false;
    if (!b_esc(prompt))
        return false;
    /* 图1：上屏；图2：下屏 */
    if (!b_add("\"},{\"type\":\"image_url\",\"image_url\":{\"url\":"
               "\"data:image/png;base64,"))
        return false;
    if (!add_shot(0))
        return false;
    if (!b_add("\"}},{\"type\":\"image_url\",\"image_url\":{\"url\":"
               "\"data:image/png;base64,"))
        return false;
    if (!add_shot(1))
        return false;
    if (!b_add("\"}}]}]}"))
        return false;
    return true;
}

/* ------------------------------------------------------------------ JSON 取值 */
static size_t put_utf8(char *o, uint32_t cp)
{
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    o[0] = (char)(0xE0 | (cp >> 12));
    o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
}

/* 从 json 里取一个字符串字段（quoted_field 要带引号，例如 "\"content\""）。 */
static bool json_field_string(const char *json, const char *quoted_field,
                              char *out, size_t cap)
{
    const char *p = strstr(json, quoted_field);
    size_t      o = 0;

    if (!p)
        return false;
    p += strlen(quoted_field);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        ++p;
    if (*p != ':')
        return false;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
        ++p;
    if (*p != '"')
        return false;
    ++p;

    while (*p && o + 4 < cap) {
        if (*p == '"')
            break;
        if (*p == '\\' && p[1]) {
            ++p;
            switch (*p) {
            case 'n': out[o++] = '\n'; ++p; break;
            case 'r': out[o++] = '\r'; ++p; break;
            case 't': out[o++] = ' ';  ++p; break;
            case '"': out[o++] = '"';  ++p; break;
            case '\\': out[o++] = '\\'; ++p; break;
            case '/': out[o++] = '/';  ++p; break;
            case 'u': {
                unsigned cp = 0;

                if (sscanf(p + 1, "%4x", &cp) == 1) {
                    o += put_utf8(out + o, cp);
                    p += 5;
                } else {
                    ++p;
                }
                break;
            }
            default: out[o++] = *p; ++p; break;
            }
            continue;
        }
        out[o++] = *p++;
    }
    out[o] = '\0';
    return o > 0;
}

/* ------------------------------------------------------------------ 按键表 */
static const struct { const char *name; u32 mask; } k_keys[] = {
    { "A", KEY_A }, { "B", KEY_B }, { "X", KEY_X }, { "Y", KEY_Y },
    { "L", KEY_L }, { "R", KEY_R },
    { "UP", KEY_DUP }, { "DOWN", KEY_DDOWN },
    { "LEFT", KEY_DLEFT }, { "RIGHT", KEY_DRIGHT },
    { "START", KEY_START }, { "SELECT", KEY_SELECT },
};

static u32 name_mask(const char *name, size_t n)
{
    char up[16];
    size_t i;

    if (n >= sizeof up)
        return 0;
    for (i = 0; i < n; ++i) {
        char c = name[i];

        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        up[i] = c;
    }
    up[n] = '\0';
    for (i = 0; i < sizeof k_keys / sizeof k_keys[0]; ++i)
        if (strcmp(up, k_keys[i].name) == 0)
            return k_keys[i].mask;
    return 0;
}

static const char *mask_name(u32 m)
{
    size_t i;

    for (i = 0; i < sizeof k_keys / sizeof k_keys[0]; ++i)
        if (k_keys[i].mask == m)
            return k_keys[i].name;
    return "?";
}

struct Act {
    u32 mask;
    int ms;
};

/* 解析模型给的 content（{"say":"...","keys":["DOWN","HOLD:RIGHT:800"]}）。
 * 宽容一点：找第一个 '[' 之后的内容；最多 max 个动作；认不出的键丢掉。 */
static int parse_actions(const char *content, struct Act *a, int max,
                         char *say, size_t saycap)
{
    const char *p = strstr(content, "\"keys\"");
    int         n = 0;

    say[0] = '\0';
    json_field_string(content, "\"say\"", say, saycap);

    if (!p)
        return 0;
    p = strchr(p, '[');
    if (!p)
        return 0;
    ++p;
    while (*p && *p != ']' && n < max) {
        char   tok[40];
        size_t tl = 0;

        while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r')
            ++p;
        if (*p != '"')
            break;
        ++p;
        while (*p && *p != '"' && tl + 1 < sizeof tok)
            tok[tl++] = *p++;
        tok[tl] = '\0';
        if (*p == '"')
            ++p;
        if (strncmp(tok, "HOLD:", 5) == 0) {
            char *c = strchr(tok + 5, ':');

            if (c) {
                u32 m = name_mask(tok + 5, (size_t)(c - (tok + 5)));

                if (m) {
                    a[n].mask = m;
                    a[n].ms   = atoi(c + 1);
                    ++n;
                }
            }
        } else {
            u32 m = name_mask(tok, tl);

            if (m) {
                a[n].mask = m;
                a[n].ms   = 120;
                ++n;
            }
        }
    }
    return n;
}

/* ------------------------------------------------------------------ 输入注入 */
static vu32 *g_hid;                         /* 映射到的 HID 共享内存 */

static bool hid_inject_init(void)
{
    Handle h = 0;
    u32   *cmd;
    Result r;
    Handle memh;

    if (g_hid)
        return true;

    r = srvGetServiceHandle(&h, "hid:USER");
    if (R_FAILED(r)) {
        alog("hid: srvGetServiceHandle(hid:USER) fail %08lx", (unsigned long)r);
        return false;
    }
    cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(0xA, 0, 0);     /* HIDUSER_GetHandles */
    r = svcSendSyncRequest(h);
    if (R_FAILED(r)) {
        alog("hid: GetHandles fail %08lx", (unsigned long)r);
        svcCloseHandle(h);
        return false;
    }
    memh = (Handle)cmd[3];
    {
        void *page = mappableAlloc(0x1000);

        if (!page) {
            alog("hid: mappableAlloc fail");
            svcCloseHandle(h);
            return false;
        }
        memset(page, 0, 0x1000);
        r = svcMapMemoryBlock(memh, (u32)page, (MemPerm)3, (MemPerm)0x10000000);
        if (R_FAILED(r)) {
            alog("hid: MapMemoryBlock fail %08lx", (unsigned long)r);
            svcCloseHandle(h);
            return false;
        }
        g_hid = (vu32 *)page;
    }
    alog("hid: mapped %p idx=%u tick0=%08x tick1=%08x",
         g_hid, (unsigned)g_hid[4],
         (unsigned)g_hid[0], (unsigned)g_hid[1]);
    return true;
}

/* 往 8 个 pad 槽的「按住键」字 OR 进 mask，持续 ms 毫秒，然后清掉。
 * libctru hidScanInput: kHeld = hidSharedMem[10 + Id*4]（Id 是 [4]，0..7）。
 * 2ms 打一次 → 就算 hid 系统模块在中间写新槽也被立刻补上。 */
static void hold_key(u32 mask, int ms)
{
    u64 t0;

    if (!mask)
        return;
    if (ms < 40)
        ms = 40;
    if (ms > 3000)
        ms = 3000;
    if (!g_hid)
        return;

    t0 = osGetTime();
    while ((int)(osGetTime() - t0) < ms) {
        for (int i = 0; i < 8; ++i)
            g_hid[10 + i * 4] |= mask;
        svcSleepThread(2000000LL);
    }
    for (int i = 0; i < 8; ++i)
        g_hid[10 + i * 4] &= ~mask;
    svcSleepThread(40000000LL);
}

/* ------------------------------------------------------------------ 网络 */
static bool net_setup(void)
{
    if (R_FAILED(socInit(s_soc_buf, sizeof s_soc_buf)))
        alog("socInit failed (继续试 curl)");
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        alog("curl_global_init failed");
        return false;
    }
    return true;
}

typedef struct {
    char  *p;
    size_t n, cap;
    int    ovf;
} Resp;

static size_t sink(char *d, size_t sz, size_t cnt, void *u)
{
    Resp  *r = u;
    size_t n = sz * cnt;

    if (r->n + n + 1 > r->cap) {
        r->ovf = 1;
        return 0;
    }
    memcpy(r->p + r->n, d, n);
    r->n += n;
    r->p[r->n] = '\0';
    return n;
}

static int xfer_cb(void *p, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)p; (void)a; (void)b; (void)c; (void)d;
    if ((HID_PAD & g_hotkey) == g_hotkey) {
        g_abort_req = 1;
        g_open_panel_req = 1;           /* 中止后把面板叫出来（见 worker） */
        return 1;                       /* 非 0 = 中止本次传输 */
    }
    return 0;
}

/* 走一步：截图 → 请求模型 → 执行模型给的按键。
 * 返回 1 成功；0 失败（调用方会等一会儿）；-1 用户叫停。 */
static int do_step(int step)
{
    char   key[220] = "", base[180], model[64], tmp[180];
    char   task[720], prompt[1900], url[260], auth[320];
    char   content[900], say[120];
    struct Act acts[8];
    int    nacts, i, finished = 0;
    Resp   resp;
    CURL  *c;
    CURLcode rc;
    struct curl_slist *hdr = NULL;

    if (!read_key(key, sizeof key)) {
        alog("step %d: 没有 API Key（%s）", step, KEY_PATH);
        return 0;
    }

    ini_get("base", tmp, sizeof tmp);
    if (!tmp[0])
        snprintf(tmp, sizeof tmp, "https://api.deepseek.com");
    snprintf(base, sizeof base, "%s", tmp);
    {
        size_t l = strlen(base);

        while (l > 0 && base[l - 1] == '/')
            base[--l] = '\0';
    }
    ini_get("model", model, sizeof model);
    if (!model[0])
        snprintf(model, sizeof model, "deepseek-flash");

    read_task(task, sizeof task);
    snprintf(prompt, sizeof prompt,
        "你是 Nintendo 3DS 的操控员。你会看到两张当前实时截图："
        "图1=上屏(400x240)，图2=下屏(320x240)。\n"
        "任务：%s\n"
        "已执行动作：%s\n"
        "这是第 %d 步。请观察画面决定下一步，只输出一行 JSON，不要 markdown：\n"
        "{\"say\":\"一句中文判断\",\"keys\":[\"A\"]}\n"
        "任务完成时再加 \"done\":true（例如 {\"say\":\"完成了\",\"keys\":[],\"done\":true}），"
        "插件会停止继续问。\n"
        "规则：keys 按顺序执行，最多 6 个，每个按一下约 120 毫秒；"
        "长按写 \"HOLD:RIGHT:800\"（最长 3000）。\n"
        "可用键名：A B X Y L R UP DOWN LEFT RIGHT START SELECT。\n"
        "没有想做的就 keys:[]。画面没变化时换个做法，别重复无效动作；"
        "菜单里一般先移光标再按 A，返回用 B。",
        task, s_hist[0] ? s_hist : "（还没动作）", step);

    if (!build_body(model, prompt)) {
        alog("step %d: 请求体太大（body overflow）", step);
        return 0;
    }

    snprintf(url, sizeof url, "%s/chat/completions", base);
    resp.p = s_resp;
    resp.n = 0;
    resp.cap = sizeof s_resp;
    resp.ovf = 0;
    s_resp[0] = '\0';
    g_abort_req = 0;

    c = curl_easy_init();
    if (!c) {
        alog("step %d: curl_easy_init fail", step);
        return 0;
    }
    snprintf(auth, sizeof auth, "Authorization: Bearer %s", key);
    hdr = curl_slist_append(hdr, "Content-Type: application/json");
    hdr = curl_slist_append(hdr, auth);

    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, s_body);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, sink);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 40L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "AIConsole-agent-plugin/0.1");

    rc = curl_easy_perform(c);
    {
        long code = 0;

        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_slist_free_all(hdr);
        curl_easy_cleanup(c);

        if (g_abort_req)
            return -1;
        if (rc != CURLE_OK) {
            alog("step %d: curl rc=%d %s", step, (int)rc, curl_easy_strerror(rc));
            return 0;
        }
        if (code != 200) {
            alog("step %d: HTTP %ld body=%.200s", step, code, s_resp);
            alog("step %d: 请求体 %u 字节 model=%s", step, (unsigned)b_len, model);
            return 0;
        }
    }

    if (!json_field_string(s_resp, "\"content\"", content, sizeof content)) {
        alog("step %d: 响应里没有 content: %.200s", step, s_resp);
        return 0;
    }

    nacts = parse_actions(content, acts, 8, say, sizeof say);
    snprintf(g_last_say, sizeof g_last_say, "%s", say);
    {
        const char *d = strstr(content, "\"done\"");
        bool done = false;

        if (d) {
            const char *c = strchr(d, ':');

            if (c) {
                ++c;
                while (*c == ' ' || *c == '\t')
                    ++c;
                if (strncmp(c, "true", 4) == 0)
                    done = true;
            }
        }
        if (done)
            finished = 1;
    }
    {
        char names[160];
        size_t o = 0;

        for (i = 0; i < nacts && o + 24 < sizeof names; ++i)
            o += (size_t)snprintf(names + o, sizeof names - o, "%s%s",
                                  i ? ">" : "", mask_name(acts[i].mask));
        names[o] = '\0';
        alog("step %d say=%.80s | %d: %s", step, say, nacts,
             nacts ? names : "(wait)");
    }

    /* 历史摘要（最多留 250 字节，旧的整段清掉重来 —— 不是关键数据） */
    {
        char add[140];
        int  o = 0;

        o += snprintf(add, sizeof add, "%d:", step);
        for (i = 0; i < nacts && o + 16 < (int)sizeof add; ++i)
            o += snprintf(add + o, sizeof add - (size_t)o, "%s%s",
                          i ? ">" : "", mask_name(acts[i].mask));
        if (!nacts)
            snprintf(add + o, sizeof add - (size_t)o, "(wait)");
        if (strlen(s_hist) + strlen(add) + 4 > 250)
            s_hist[0] = '\0';
        strncat(s_hist, add, sizeof s_hist - strlen(s_hist) - 1);
        strncat(s_hist, "; ", sizeof s_hist - strlen(s_hist) - 1);
    }

    if (g_op_bottom) {
        for (i = 0; i < nacts; ++i)
            hold_key(acts[i].mask, acts[i].ms);
    } else if (nacts) {
        alog("step %d: op_bottom=off，跳过 %d 个按键", step, nacts);
    }

    return finished ? 2 : 1;
}

/* ------------------------------------------------------------------ 面板与状态
 *
 * 2026-12-27：把「按热键直接开关 AI」改成 **热键呼出整屏面板**（遮住整个下屏，
 * 仿 Rosalina 菜单）：
 *   · 任何时候按热键（agent.ini hotkey=，默认 L+R+SELECT）→ 下屏整屏画成
 *     「AI 操控员」面板；再按一次或 B 收起。
 *   · 面板里 ↑↓ 选行、A 切换：
 *       AI 操控    开/关   （关着时面板收起就闲着）
 *       展示上屏   开/关   （面板里缩略显示当前上屏 400x240 → 240x144）
 *       操作下屏   开/关   （关掉后 AI 只观察、不注入按键）
 *   · 面板收起后 AI 才跑原来的循环（抓上下屏 → 视觉模型 → 注入按键）。
 *   · 请求进行中按热键 = 中止当前请求并把面板叫出来。
 *   · 已知取舍：面板开着时按键游戏也会收到（不拦游戏输入）；真机没验过。
 *   · 语音命令尚未实现（下一步），所以面板里不摆死键。
 */

static u32 keymask_one(const char *n)
{
    static const struct { const char *n; u32 m; } T[] = {
        {"A", KEY_A}, {"B", KEY_B}, {"X", KEY_X}, {"Y", KEY_Y},
        {"L", KEY_L}, {"R", KEY_R}, {"ZL", KEY_ZL}, {"ZR", KEY_ZR},
        {"START", KEY_START}, {"SELECT", KEY_SELECT},
        {"UP", KEY_DUP}, {"DOWN", KEY_DDOWN},
        {"LEFT", KEY_DLEFT}, {"RIGHT", KEY_DRIGHT},
    };

    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i)
        if (!strcmp(n, T[i].n))
            return T[i].m;
    return 0;
}

/* "L+R+SELECT" → 掩码；坏名字跳过，全脏返回 0（调用方保留默认）。 */
static u32 parse_hotkey(const char *s)
{
    char buf[64];
    u32  m = 0;

    snprintf(buf, sizeof buf, "%s", s);
    for (char *p = buf; p && *p; ) {
        char *e = strchr(p, '+');
        char *b = p;

        if (e)
            *e = '\0';
        while (*b == ' ')
            ++b;
        {
            size_t n = strlen(b);

            while (n > 0 && b[n - 1] == ' ')
                b[--n] = '\0';
        }
        m |= keymask_one(b);
        p = e ? e + 1 : NULL;
    }
    return m;
}

/* 画一整屏面板（下屏）。g_mirror 开着时把上屏缩略图嵌进来。 */
static void panel_draw(void)
{
    static const char *const NAMES[3] = { "AI 操控", "展示上屏", "操作下屏" };
    char l[128];
    int  y;

    if (!ov_begin())
        return;
    ov_fill(0, 0, OV_W, OV_H, 10, 14, 22);
    ov_frame(0, 0, OV_W, OV_H, 0, 150, 166);

    ov_text(8, 4, 200, "AI 操控员", 120, 235, 240);
    ov_text(232, 4, 314, g_ai_run ? "运行中" : "待机", 120, 235, 240);

    if (g_mirror) {
        LcdFb f;

        ov_fill(8, 22, 240, 144, 0, 0, 0);
        if (lcd_visible(0, &f) == 0)
            lcd_grab(&f, 0, 0, 400, 240, s_rgb);
        ov_mirror(8, 22, 240, 144, s_rgb, 400, 240);
        ov_frame(8, 22, 240, 144, 0, 150, 166);
        y = 170;
        for (int i = 0; i < 3; ++i) {
            const bool *v = i == 0 ? &g_ai_run : i == 1 ? &g_mirror : &g_op_bottom;

            snprintf(l, sizeof l, "%s%s: %s", i == g_sel ? "> " : "  ",
                     NAMES[i], *v ? "开" : "关");
            ov_text(8, y, 314, l,
                    i == g_sel ? 255 : 205, i == g_sel ? 230 : 215,
                    i == g_sel ? 150 : 230);
            y += 16;
        }
        ov_text(8, 220, 314, "A 切换  B 关闭", 150, 170, 190);
    } else {
        ov_fill(8, 26, 304, 1, 0, 110, 120);

        y = 38;
        for (int i = 0; i < 3; ++i) {
            const bool *v = i == 0 ? &g_ai_run : i == 1 ? &g_mirror : &g_op_bottom;

            snprintf(l, sizeof l, "%s %s", i == g_sel ? ">" : " ", NAMES[i]);
            ov_text(8, y, 220, l,
                    i == g_sel ? 255 : 225, i == g_sel ? 235 : 230,
                    i == g_sel ? 160 : 240);
            ov_text(236, y, 314, *v ? "开" : "关",
                    i == g_sel ? 255 : 185, i == g_sel ? 230 : 205,
                    i == g_sel ? 150 : 195);
            y += 24;
        }

        ov_fill(8, y + 2, 304, 1, 0, 110, 120);
        y += 8;

        read_task(l, sizeof l);
        {
            char *nl = strchr(l, '\n');
            char  line[160];

            if (nl)
                *nl = '\0';
            snprintf(line, sizeof line, "任务 %s", l);
            ov_text(8, y, 312, line, 200, 215, 225);
            y += 18;
        }
        snprintf(l, sizeof l, "上次 %s", g_last_say[0] ? g_last_say : "-");
        ov_text(8, y, 312, l, 200, 215, 225);
        y += 18;
        snprintf(l, sizeof l, "网络 %s  按键 %s  第 %d 步",
                 g_net_ok ? "OK" : "--", g_hid_ok ? "OK" : "--", g_step_no);
        ov_text(8, y, 312, l, 150, 170, 190);

        ov_text(8, 216, 312, "↑↓选择 A切换 B关闭", 150, 170, 190);
    }

    ov_end();
}

/* ------------------------------------------------------------------ 线程与入口 */
static u32     g_stack[12288];              /* 48KB */
static Handle  g_thread;

static bool ai_ensure_init(void)
{
    if (!g_net_ok)
        g_net_ok = net_setup();
    if (!g_hid_ok)
        g_hid_ok = hid_inject_init();
    return g_net_ok && g_hid_ok;
}

static void worker(void *arg)
{
    u32  prev, prev_combo = 0;
    int  step = 0;
    char cfg[64];

    (void)arg;
    thread_tls();
    alog("boot: agent plugin up (panel hotkey)");

    ini_get("hotkey", cfg, sizeof cfg);
    if (cfg[0]) {
        u32 m = parse_hotkey(cfg);

        if (m)
            g_hotkey = m;
        else
            alog("hotkey parse fail: %.40s（用默认）", cfg);
    }
    /* 开机自启动：AIConsole 关闭时会直接删掉 default.3gx（不挂载）；
     * 这里再读一次做保险（例如别处还有一份副本被 Luma 加载了）。 */
    ini_get("autostart", cfg, sizeof cfg);
    if (cfg[0] == '0') {
        alog("autostart=0 -> idle（插件不工作）");
        return;
    }

    prev = HID_PAD;
    for (;;) {
        u32  pad   = HID_PAD;
        u32  edge  = pad & ~prev;
        bool combo = (pad & g_hotkey) == g_hotkey;
        bool combo_edge = combo && !prev_combo;

        prev = pad;
        prev_combo = combo;

        if (combo_edge) {
            g_panel = !g_panel;
            g_sel   = 0;
            alog("panel: %s", g_panel ? "open" : "close");
            if (g_panel) {
                /* 等热键松开再进面板，免得一开就误读成菜单按键 */
                for (int i = 0; i < 300 && (HID_PAD & g_hotkey) == g_hotkey; ++i)
                    svcSleepThread(10000000LL);
                prev = HID_PAD;
            }
        }

        if (g_panel) {
            if (edge & KEY_B) {
                g_panel = false;
                alog("panel: close by B");
                continue;
            }
            if (edge & KEY_UP) {
                if (g_sel > 0) --g_sel; else g_sel = 2;
            } else if (edge & KEY_DOWN) {
                g_sel = (g_sel + 1) % 3;
            } else if (edge & KEY_A) {
                if (g_sel == 0) {
                    g_ai_run = !g_ai_run;
                    if (g_ai_run) {
                        step = 0;
                        s_hist[0] = '\0';
                        g_last_say[0] = '\0';
                        g_abort_req = 0;
                    }
                    alog("panel: ai_run=%d", (int)g_ai_run);
                } else if (g_sel == 1) {
                    g_mirror = !g_mirror;
                    alog("panel: mirror=%d", (int)g_mirror);
                } else {
                    g_op_bottom = !g_op_bottom;
                    alog("panel: op_bottom=%d", (int)g_op_bottom);
                }
            }
            panel_draw();
            svcSleepThread(20000000LL);
            continue;
        }

        if (!g_ai_run) {
            svcSleepThread(15000000LL);
            continue;
        }

        if (g_abort_req) {
            g_abort_req = 0;
            g_ai_run = false;
            alog("STOP (during request)");
            continue;
        }
        if (!ai_ensure_init()) {
            if (!g_net_ok)
                alog("net_setup failed");
            if (!g_hid_ok)
                alog("hid_inject_init failed（按键注入不可用）");
            g_ai_run = false;
            alog("STOP (init failed)");
            continue;
        }

        ++step;
        g_step_no = step;
        {
            int r = do_step(step);

            if (r < 0) {
                g_abort_req = 0;
                g_ai_run = false;
                alog("STOP (aborted)");
                if (g_open_panel_req) {
                    g_open_panel_req = false;
                    g_panel = true;
                    g_sel   = 0;
                    alog("panel: open (after abort)");
                }
            } else if (r == 2) {
                g_ai_run = false;
                alog("DONE (模型说任务完成)");
            } else if (r == 0) {
                svcSleepThread(1200000000LL);   /* 失败缓 1.2s */
            }
        }
    }
}

int main(void)
{
    srvInit();
    fsInit();

    if (R_FAILED(svcCreateThread(&g_thread, (ThreadFunc)worker, 0,
                                 g_stack + sizeof(g_stack) / 4, 0x30, -1)))
        return 0;
    return 0;                       /* 必须立刻返回：加载器还等着跳游戏入口 */
}
