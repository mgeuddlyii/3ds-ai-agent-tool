/*
 * sysinfo.c -- sys.info 动作的采集（app 层）
 *
 * 报的是**这台机器与本软件**的确定事实，不做任何猜测。
 *
 * ★ 2026-12-06：原来这里写着"刻意不报固件版本、SD 剩余容量、电量，
 *   因为 3DS 上没有公开接口"。那句话是**错的**，而且代价不小 ——
 *   它让模型以为这些数读不到，于是用户问"还剩多少空间"时，
 *   模型只能编一个数，或者照着这句话回一句"读不到"。
 *   实际接口一直都有：
 *     osGetFirmVersion()            <3ds/os.h>           固件版本
 *     PTMU_GetBatteryLevel()        <3ds/services/ptmu.h> 电量 0..5
 *     FSUSER_GetFreeBytes()         <3ds/services/fs.h>   分区剩余字节
 *   **能读的就说，读不到的才说读不到** —— 这句话本身没错，
 *   错的是把"能读"当成了"读不到"。
 *
 * 仍然不报的东西：内核版本、CTR 硬件序列号。
 * 前者对用户没有意义，后者是**唯一标识一台机器**的东西，不该进 system 消息
 * （那份内容下一轮就发给云端了）。
 */

#include "sysinfo.h"

#include "app.h"
#include "config.h"
#include "doubao.h"
#include "provider.h"

#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "uistr.h"

/* 文件在不在。用 stat 而不是 fopen：只需要"有没有"，
 * 而 fopen 成功与否还会顺手把文件建出来（O_CREAT 是默认行为）——
 * 一个只读动作去创建文件，那就不叫只读了。 */
static bool exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* 两个服务都**只拉一次**。失败也记下来，不重试 ——
 * 每次失败都会在系统日志里留一条，而 srv 的句柄是有上限的。
 * 分开两个开关：fs 起来了、ptmu 没起来时，剩余空间照样能报。 */
static bool ensure_fs(void)
{
    static int st = -1;

    if (st < 0)
        st = R_SUCCEEDED(fsInit()) ? 1 : 0;
    return st == 1;
}

static bool ensure_ptmu(void)
{
    static int st = -1;

    if (st < 0)
        st = R_SUCCEEDED(ptmuInit()) ? 1 : 0;
    return st == 1;
}

/* snprintf 的返回值是"本该写多少"，不是"实际写了多少"。
 * 累计值一旦超过 cap，下一句里的 `cap - n` 就会在 size_t 上**下溢**
 * 成一个天文数字，snprintf 照着这个长度往缓冲外面写 ——
 * 这类越界不会当场报错，只在之后某次分配时莫名其妙地崩。
 * 原来这一串追加全都有这个隐患（只是当前内容短、还没够到），
 * 统一收进这个宏：每次追加前先把 n 夹回 [0, cap-1]，永远留得下 '\0'。 */
#define APP(...)                                                          \
    do {                                                                  \
        if (n >= cap)                                                     \
            n = cap - 1;                                                  \
        int _w = snprintf(out + n, cap - n, __VA_ARGS__);                  \
        if (_w > 0)                                                       \
            n += (size_t)_w;                                              \
    } while (0)

void sysinfo_collect(char *out, size_t cap)
{
    const AppConfig     *c = app_cfg();
    const ProviderDef   *p;
    size_t               n = 0;

    if (!out || cap < 2)
        return;

    out[0] = '\0';

    /* ---- 机型 ----
     * 用 APT_CheckNew3DS() 而不是读硬件 ID：3DS 上没有公开的
     * "我是哪一型"接口，而 apt 能判断的这条"是不是新架构"，
     * 对回答"这台机器跑不跑得动"来说更贴题 ——
     * 用户真正想知道的是它够不够快，不是它的商品型号。
     * 读不到就明说读不到，不拿"大概是 3DS"糊过去。 */
    {
        bool new3ds = false;
        if (R_SUCCEEDED(APT_CheckNew3DS(&new3ds)))
            APP(S(S0739), new3ds ? S(S0740) : S(S0741));
        else
            APP("%s", S(S0742));
    }

    /* ---- 固件版本 ----
     * osGetFirmVersion() 的编码是 SYSTEM_VERSION(major,minor,rev) =
     * (major<<24)|(minor<<16)|(rev<<8)，低 8 位是别的标志，要掩掉。
     * 系统设置里显示成 "11.17.0-50"，那个 -50 是**浏览器版本**，
     * 没有公开接口，所以这里只报三段 —— 不补齐，也不编。 */
    {
        u32 v = osGetFirmVersion();
        int major = (int)((v >> 24) & 0xFF);
        int minor = (int)((v >> 16) & 0xFF);
        int rev   = (int)((v >> 8) & 0xFF);

        if (v)
            APP(S(S1016), major, minor, rev);
    }

    /* ---- 本软件状态 ---- */
    APP(S(S0743), c->launches, c->version);

    /* ---- 本机时钟 ----
     * osGetTime() 是"1900-01-01 起的毫秒数"，本身**不带时区**；
     * 3DS 的 RTC 由用户在系统设置里按本地时间设定，所以原样打印出来
     * 就是用户手腕上那个钟。这里刻意**不做** UTC→本地 换算 ——
     * libctru 没有公开的时区接口，硬套 +8 只对一部分人正确，
     * 而"时间差了八小时"比"不知道时区"更容易把人带沟里。
     * 用 gmtime_r 而不是 localtime_r：新库 TZ 默认 UTC，两者结果相同，
     * 但前者不依赖环境变量，意图也更明确。 */
    {
        time_t    now = time(NULL);
        struct tm tmv;

        if (now != (time_t)-1 && gmtime_r(&now, &tmv) != NULL)
            APP(S(S1015), tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                tmv.tm_hour, tmv.tm_min);
    }

    /* ---- 电量 ----
     * PTMU 的 level 是 0..5（5 = 满格），不是百分比 ——
     * 换算成百分比只能靠乘 20，那是**编**出来的精度，所以照原样报 5 格制。 */
    if (ensure_ptmu()) {
        u8 lv = 0, chg = 0;

        if (R_SUCCEEDED(PTMU_GetBatteryLevel(&lv)) && lv <= 5) {
            bool charging = R_SUCCEEDED(PTMU_GetBatteryChargeState(&chg)) && chg;

            APP(S(charging ? S1018 : S1017), (int)lv);
        }
    }

    /* ---- SD 卡剩余空间 ----
     * 只报**剩余**，不报总容量：总容量得再开一次分区控制调用，
     * 而用户真正会用到的是"还能不能放下这个文件"。
     * 单位取 MB 而不是 GB：%f 在 newlib 上要额外链 _printf_float，
     * 没链的话打出来是空 —— 那又是一种"看着像数、其实是假"的输出。 */
    if (ensure_fs()) {
        FS_Archive sd;

        if (R_SUCCEEDED(FSUSER_OpenArchive(&sd, ARCHIVE_SDMC,
                                           fsMakePath(PATH_EMPTY, "")))) {
            u64 freeb = 0;

            if (R_SUCCEEDED(FSUSER_GetFreeBytes(&freeb, sd)))
                APP(S(S1019), (int)(freeb / (1024ULL * 1024ULL)));
            FSUSER_CloseArchive(sd);
        }
    }

    /* ★ provider_find() 找不到时返回**默认那家**（provider.h 有说明）。
     * 这里必须比名字：配置里写错一个名字时，早先的判空写法会报出
     * 默认那家的名 —— 那是**在说谎**，而且用户正靠这条判断自己配错了没有。 */
    p = provider_find(c->ai.provider);
    if (p && !strcmp(p->name, c->ai.provider))
        APP(S(S0744), p->name, provider_note(p));
    else
        APP(S(S0745), c->ai.provider[0] ? c->ai.provider : S(S0044));

    /* ---- 卡上有没有登录态：只说在不在，不说内容 ----
     * 登录态是凭据，绝不能进 system 消息 —— 它下一轮就发给云端了。
     * 这里只报"有/无"。 */
    APP(S(S0746), exists(DB_COOKIE_FILE) ? S(S0747) : S(S0748));

    /* ---- 几个关键文件在不在 ----
     * 逐个 stat 判存在；不存在就是"没有"，不猜。 */
    APP(S(S0749), exists("sdmc:/3ds/aiconsole/out") ? S(S0750) : S(S0751));
    APP(S(S0752), exists("sdmc:/3ds/aiconsole/guide_model.bin") ? S(S0627)
                                                                : S(S0753));

    /* 撞到上限时留一条记录。
     *
     * 截断会切在汉字中间 —— 界面上是半个乱码字，而"模型为什么漏报了一项"
     * 从界面上完全看不出来。当前这份内容实测约 350 B / 480 B（各字段都是
     * 定长文案 + 固定长度的服务商名），离上限还有余量；这条日志是为了
     * **将来**真撞上时能立刻定位，而不是又靠猜。 */
    if (n >= cap - 1)
        app_note("sysinfo: TRUNCATED n=%d cap=%d", (int)n, (int)cap);
}

#undef APP
