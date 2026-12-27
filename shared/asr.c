/*
 * asr.c -- 见 asr.h
 *
 * ── 一次请求长什么样 ────────────────────────────────────────────
 *   POST <url>                       multipart/form-data
 *     part 1  file        audio/wav  ← 我们现场拼 44 字节 WAV 头 + 原始 PCM
 *     part 2  model                  ← 厂商的模型 id
 *     part 3  language               ← 中文场景
 *   Authorization: Bearer <key>
 *
 * 现场拼 WAV 头而不是直接喂裸 PCM，是因为各家 /audio/transcriptions 的
 * 探测顺序不一样：有些看 Content-Type、有些看文件名扩展名、有些干脆
 * 顺序试。给一个**完整合法的 16kHz 单声道 16bit WAV** 是唯一不靠猜的写法。
 *
 * ── 为什么必须支持二进制 body ───────────────────────────────────
 * 旧的 HxReq.post 是 const char*，curl 那边按 strlen 取长度；
 * 而音频里 NUL 字节多得是（静音段就是一串 0），一截就成了半段 WAV，
 * 服务端报的错却是"这个文件格式不对"—— 指向完全错误的方向。
 * 所以 httpx 加了 post_raw / post_raw_len 这一对，老字段原样保留。
 */

#include "asr.h"

#include "httpx.h"
#include "voice.h"

/* 本文件用到 u8/u16（写 WAV 头要按字节塞），而 <3ds.h> 之外没人给这个 typedef。
 * ⚠️ 只 include <3ds/types.h> 也行，但别把 <3ds.h> 删了再靠别处的传递包含 ——
 *    voice.c 里它顺手拿到了 micInit / svcGetSystemTick，两边要保持一致。 */
#include <3ds.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uistr.h"          /* uistr_lang()：按界面语言选服务商 */

/* ★★ 内置的语音识别 Key（2026-10-17 用户要求"别人也能直接用"）。
 *
 * 取舍必须说清楚：
 *   · 好处：装上就能按住 ZL 说话，不用先教用户去注册什么平台。
 *   · 代价：**这是明文写在二进制里的**。任何人解开 .cia/.3dsx 都能拿到它，
 *     也就是说这把 Key 会变成"公共的"。额度、速率限制、甚至账号风险，
 *     都由 Key 的主人承担 —— 这不是技术缺陷，是内置 Key 的必然属性。
 *
 * 因此优先级是：**asr.txt 里的 key 覆盖这个内置值**。
 * 想用自己的 Key（或怀疑内置的被刷爆了），写 asr.txt 即可，不用重编程序。
 *
 * ★ 2026-12-04：**内置 Key 已移除**。此前留在这里的那把是硅基流动的，
 *   当时的判断是"该账号余额为 0、被刷也无所谓"；后来用户确认**那个账户
 *   里是有钱的**，公开在这份源码里等于把余额交给全网，所以清空。
 *
 *   ⚠️ 语音的默认凭据改由**百度**承担（见下方 ASR_BAIDU_AK/SK）：
 *   asr.txt 一个都没有时，按住 ZL 也能说话；asr.txt 里填了就以它为准。
 *
 *   真正的付费 Key（对话用的那几把）**一律不进仓库**，见 .gitignore 的说明。 */
#define ASR_BUILTIN_KEY ""

/* ★ 2026-12-04：**百度语音的凭据内置为默认值**（用户明确要求"开放"）。
 *   为什么敢内置：百度短语音识别是「个人 5 万次、一次性发放、不按天清零」，
 *   不是按天算的免费额度，也不像硅基那样"账户欠 6 分就全体 402"；
 *   被刷的后果是这 5 万次用得快，而不是产生账单或拖垮别的付费资源。
 *   与 ASR_BUILTIN_KEY 那把硅基 Key 的关键区别就在这里 —— 那把所属账户
 *   **有余额**，所以必须清掉；这把所属账户只有语音额度。
 *
 *   asr.txt 里写了 key_baidu= 的，以 asr.txt 为准（解析在 asr_reset 之后）。 */
#define ASR_BAIDU_AK "XHEoHE2CluTX9sDRHte9EdDL"
#define ASR_BAIDU_SK "nNZH4IKpK3l8DNrLbpYiAuNnM0CsCmyp"

/* 编译期白名单。**只能往这儿加**，配置文件改不了里面的 url。 */
static const AsrDef kAsrTable[] = {
    {
        "siliconflow",
        "https://api.siliconflow.cn/v1/audio/transcriptions",
        /* ★ 用免费的那个（2026-10-17 用户确认 XingChenASR-V3.2-Ultra 免费）。
         *   实测 HTTP 200，返回 `{"duration":1.0,"text":"","usage":{...}}` ——
         *   结构与 SenseVoiceSmall 完全兼容，**解析代码一行都不用改**。
         *   选 Ultra 而不是 Diarize 版：后者带 speaking 分段（我们单人语音输入用不上），
         *   Ultra 是同系列里识别质量最高的一档，而两者都免费。 */
        "XingChenAGI/XingChenASR-V3.2-Ultra",
        "zh",
    },
    /* ⚠️⚠️ "openai" 这一项留着，但它**配了 Key 也用不成**：
     * api.openai.com 在当前网络下 TCP 直接超时（本机探针实测
     * connect timed out，而 api.siliconflow.cn 是 DNS+TCP 0.09s+TLS1.3 全通）。
     * 3DS 上跑出来的现象是 curl -28，屏上只说一句"没连上" ——
     * 用户会以为是网络坏了、去查代理，其实 provider 从一开始就不该选。
     * 所以：**别把 asr.txt 的 provider 配成 openai**，除非你所在的
     * 网络能直连 api.openai.com。
     * （保留在表里是为了白名单的可读性 —— 删掉又会让"表内可选"
     *   变成"只有一个能选"，将来换了网络还得再改一次代码。） */
    {
        "openai",
        "https://api.openai.com/v1/audio/transcriptions",
        "whisper-1",
        "zh",
    },
    /* ★★ 海外那家（2026-10-24 用户要求：「中文用国内、英文用国外」）。
     *
     *   为什么是 Groq 而不是 OpenAI：**api.openai.com 在本机 TCP 直接超时**
     *   （同一时刻 api.siliconflow.cn 0.35s、api.groq.com 0.42s 全通）。
     *   换一家更好的写法没有意义 —— 连不上就是连不上。
     *
     *   为什么 Groq 改动最小：它的语音接口是 **OpenAI 兼容**的
     *   （同一个 multipart 字段名、同一个 `{"text":...}` 响应），
     *   所以 multipart 拼装、响应解析**一行都不用改**，只多一行表项。
     *   Deepgram / AssemblyAI 虽然也通，但它们要另写请求与解析
     *   （后者还是异步的，要轮询），为"换一家"付出那份代价不值得。
     *
     *   ⚠️ Groq **要自己的 Key**（免费注册 console.groq.com）。免费档实测够用：
     *   20 次/分钟、2000 次/天、每天 8 小时音频，不要信用卡。
     *   内置那把是硅基流动的，Groq 不认 —— 没配 `key_groq=` 时回退 siliconflow
     *   （见 asr_current）：宁可"用回国内那家但能用"，也不要"选了 Groq、一按就说没 Key"。
     *
     *   ★★ 2026-10-24 用户拍板：**中文也不再用硅基流动**，中英一律走这家。
     *   所以这里 lang 给 NULL（不传 language 字段）—— 语言只决定界面文字，
     *   不决定你说什么话（中文界面夹英文很常见）；5 秒短句让 Whisper 自己检测
     *   就够，按界面语言锁死反而更差。实测中文 CER 约 7.5%（短句），
     *   与国内最好那档只差不到 1 个点，而它是唯一真·永久免费的。
     *
     *   模型用 whisper-large-v3 而不是 -turbo：音频只有 5 秒，两者在这个长度上
     *   都远快于上传耗时（真正的瓶颈是 3DS 的 28 KB/s 上行），
     *   那就选更准、幻觉更少的那个（turbo 是蒸馏版，长音频 CER 差约 1.7 个点）。 */
    {
        "groq",
        "https://api.groq.com/openai/v1/audio/transcriptions",
        "whisper-large-v3",
        NULL,               /* 不传 language：中英混说交给模型自己判 */
    },
    /* ★★ 模力方舟（moark.com，Gitee 系）—— 2026-10-24 实测后加的**国内默认**。
     *
     *   为什么它排在 Groq 前面：
     *   ① **国内直连** api.moark.com 0.17s，而 console.groq.com 在本机
     *      直接 403（Cloudflare 拦），连注册那一步都过不去 —— 拿不到 Key 的
     *      免费等于不存在；
     *   ② 中文最强档之一：Qwen3-ASR-1.7B，52 种语言 + 22 种中文方言，
     *      公开基准上中文 CER 比 Whisper 低一档（同门 0.6B 在 945 条中文录音
     *      实测 CER 6.83% vs Whisper turbo 7.51%）；
     *   ③ **每日免费 100 次**（页面上写"每日免费调用次数 100"），
     *      一天说 100 句话够用；超了才 0.015 元/次；
     *   ④ 接口形态和 OpenAI 一模一样（multipart + {"text":…}），零改造。
     *
     *   ⚠️ 注册要 Gitee 账号（国内手机号即可），在 moark.com 建令牌后
     *   写进 asr.txt 的 `key_moark=`。**不写就不生效**，自动落到下一家。 */
    {
        "moark",
        "https://api.moark.com/v1/audio/transcriptions",
        "Qwen3-ASR-1.7B",
        NULL,               /* 同上：自动检测中/英，别锁死 */
    },
    /* ★★ 百度短语音识别（2026-10-25 加）—— **中文主力**。
     *
     *   为什么选它（用户原话："我不能一直给他充钱"）：
     *     · 免费额度是「个人 5 万次，**永久有效**」，不是按天清零，
     *       也不是"90 天到期"（阿里那家 10 小时/90 天，到期又得掏钱）；
     *     · 国内直连，实测 vop.baidu.com / aip.baidubce.com 均 TLS1.2 通、0.2s；
     *     · 额度是**一次性发放**，不会像硅基那样"账户欠 6 分就全体 402"。
     *
     *   协议跟别家都不一样，所以 kind = ASR_KIND_BAIDU：
     *     ① 用 API Key + Secret Key 换 access_token（30 天，过期自动重取）；
     *     ② 音频**raw POST**（Content-Type: audio/wav，参数走 URL query），
     *        不走 base64 —— 5 秒音频 base64 会涨到 213KB，raw 只有 160KB，
     *        在 3DS 这种 30KB/s 的上行上差着 2 秒。
     *     ③ 结果在 {"err_no":0,"result":["文本"]}，err_no≠0 才算失败。
     *
     *   ⚠️ **采样率坑**：3DS 麦克风是 16360Hz，百度只收 16000/8000，
     *      所以发之前必须重采样（asr_baidu_wav 里做线性插值），
     *      否则直接回"采样率不支持"，而那句话看不出是采样率的问题。 */
    {
        "baidu",
        "https://vop.baidu.com/server_api",
        NULL,               /* 百度用 dev_pid，不认 model 名 */
        "zh",
        ASR_KIND_BAIDU,
    },
    /* ★★ 2026-11-07：自定义端点（本地中转 / 自带 Key 的任意 OpenAI 兼容服务）。
     *
     *   为什么必须有这一项：云端"免费"那几家已经全部失效（硅基 402 余额不足、
     *   模力方舟要计费、Groq 注册被 Cloudflare 拦）。这时候再往表里加一家
     *   只是换个地方失效 —— 真正的解法是让**地址可由用户指定**。
     *
     *   安全边界没松：白名单里仍然只有固定的几家 + 这一项；
     *   这一项也只能填 `base_url=`，路径后缀由代码拼（/v1/audio/transcriptions），
     *   用户改不了协议形态，也改不了别的厂商的地址。
     *
     *   两种典型用法：
     *     ① 局域网里的一台电脑：base_url=http://192.168.1.5:8000
     *        （电脑上跑 whisper，3DS 只负责录音上传 —— 零成本、不依赖外网）
     *     ② 自己付费的任意 OpenAI 兼容 ASR：base_url=https://xxx/v1 ...
     *        （key= 填自己的，留空则不带 Authorization 头，本地服务不需要） */
    /* ★★ 2026-11-07：Azure 语音（**唯一境内外都免费且接口相同的**一家）。
     *
     *   为什么选它：
     *   ① 免费额度 5 音频小时/月（F0），不用卡；中国区（azure.cn）与全球区
     *      （azure.com）**是同一套 REST 接口**，只换域名 —— 一台机器出国回国
     *      都不用改代码；
     *   ② 中文用 language=zh-CN、英文用 en-US，正好对上"中英各一条"，
     *      而且是同一个接口的两个参数，不用维护两套请求；
     *   ③ 协议最简单：**raw wav 直接当 body**，一个订阅头，回包
     *      {"RecognitionStatus":"Success","DisplayText":"…"}。
     *      3DS 上没有 multipart 拼装、没有 base64 膨胀、没有 WebSocket。
     *
     *   对比被否掉的几家（2026-11-07 查证）：
     *   · 讯飞：每日 500 次免费，但接口是 **WebSocket + HMAC 签名**，3DS 上做不了；
     *   · 阿里 qwen3-asr-flash：10 小时/90 天，但只吃 base64 或 URL；
     *   · Speechmatics：480 分钟/月续期，但是自定义 JSON + base64；
     *   · Groq：真免费 8 小时/天，可惜 console 注册被 Cloudflare 403。 */
    {
        "azure",
        "",                 /* 见 azure_transcribe()：域名由 region 决定 */
        "azure",
        NULL,               /* 语言走 language= 参数，不用模型的 lang 字段 */
        ASR_KIND_AZURE,
    },
    {
        "custom",
        "",                 /* 空 = 见 asr_url_of()：运行时用 base_url 拼 */
        "whisper-1",
        "zh",
        ASR_KIND_OPENAI,
    },
};
#define ASR_TABLE_N ((int)(sizeof kAsrTable / sizeof kAsrTable[0]))

#define ASR_DEFAULT_NAME "baidu"

/* boundary 里不能有非字母数字（RFC 2046 限得死），所以是纯字母 */
#define ASR_BOUNDARY "3dsAICONSOLEasr0"

static char g_provider[24];              /* 空 = 用默认那家 */
/* ★ custom 那家的 base_url（asr.txt 里 base_url= ...）。
 *   只对 provider=custom 生效 —— 别的家仍然走编译期常量，这是白名单的底线。 */
static char g_custom_base[160];
/* Azure：region 决定域名（chinaeast2 → azure.cn，其它 → azure.com），
 * language 决定中英（zh-CN / en-US）。两者都留了默认值，
 * 这样"只填 key= 和 region=" 就能跑。 */
static char g_azure_region[24] = "eastasia";
static char g_azure_lang[16]   = "zh-CN";

/* 真正要请求的地址：固定那几家返回表里的常量，custom 用 base_url 拼后缀。 */
static const char *asr_url_of(const AsrDef *d)
{
    static char buf[224];

    if (!d)
        return "";
    if (d->url && d->url[0])
        return d->url;
    if (!g_custom_base[0])
        return "";
    snprintf(buf, sizeof buf, "%s/v1/audio/transcriptions", g_custom_base);
    return buf;
}
static char g_key[ASR_KEY_MAX];          /* **当前生效**的那把（发送时用它） */

/* ★ 两把 Key 分开存（2026-10-24）。
 *
 *   原来只有一个 g_key，它同时承担"用户覆盖值"和"当前生效值"两个角色 ——
 *   在只有一家服务商时没问题。但"中文走国内、英文走海外"要**同时**记住两把，
 *   一个变量装不下：切到 groq 时把 g_key 改成 groq 的，再切回中文就发现
 *   硅基那把不见了（表现为"中文语音突然说没配 Key"）。
 *
 *   所以拆成三个：
 *     g_key_cfg  —— asr.txt 里 `key=` 给的那把（空 = 没给）
 *     g_key_groq —— asr.txt 里 `key_groq= gsk_...`（空 = 没配海外）
 *     g_key      —— 派生值：按当前服务商挑上面某一把（或内置那把）
 *   只有 g_key 会进请求头，另外两个是配置来源。 */
static char g_key_cfg[ASR_KEY_MAX];
static char g_key_groq[ASR_KEY_MAX];

/* 最近一次 asr_transcribe 的网络阶段耗时（秒）。见 asr_last_timing()。 */
static double g_t_dns, g_t_conn, g_t_tls, g_t_total;

/* 这一次是不是"失败后重试"过的（1 = 走过重试路径）。诊断用。 */
static int g_retried;

int asr_retried(void) { return g_retried; }

void asr_last_timing(double *dns, double *conn, double *tls, double *total)
{
    if (dns)   *dns   = g_t_dns;
    if (conn)  *conn  = g_t_conn;
    if (tls)   *tls   = g_t_tls;
    if (total) *total = g_t_total;
}
static char g_key_moark[ASR_KEY_MAX];   /* 模力方舟（国内默认那家） */

/* 百度要**两把**：API Key 换 token，Secret Key 参与换 token。
 * 它们不是可以互相顶替的"两把 Key"，缺一个都换不出 access_token。 */
static char     g_key_baidu[ASR_KEY_MAX];
static char     g_secret_baidu[ASR_KEY_MAX];
/* ★ 2026-12-27：百度**默认走 http**（见 baidu_transcribe 里的实测注释）。
 *   asr.txt 写 `baidu_https=1` 可切回 https。 */
static bool     g_baidu_https;
/* access_token 缓存（30 天有效）。缓存起来是因为每按一次 ZL 都多一个
 * 往返去换 token，在 3DS 上就是白等 0.3~1 秒。
 *
 * ★ 2026-12-27：deadline 改成 u64 并落盘（baidu_token.txt）——
 *   原来用 unsigned（32 位）存 osGetTime() 毫秒，29 天的有效期一旦跨过
 *   2^32 回绕，比较就会判错（表现为偶尔莫名其妙又重新换 token）。
 *   落盘则让"重启 App 后的第一句话"也不必再换一次 token（省一次握手）。 */
static char     g_btok[192];
static u64      g_btok_deadline;        /* 到期时刻（osGetTime 毫秒，0 = 没有） */
#define BAIDU_TOK_PATH "sdmc:/3ds/aiconsole/baidu_token.txt"

/* ---- 请求体缓冲 ----
 * 容量必须按 **VOICE_CAP_BYTES（满 5 秒录音）** 算，不能拍脑袋给几 KB：
 * 以前写 4096+64+44+… 只有 5KB 出头，而 asr_transcribe 会把整段 PCM
 * memcpy 进来 —— 这是**静态数组的静态溢出**，arm-none-eabi-gcc 不会拦，
 * 真机上就是"录满 5 秒必崩、短一点没事"，最难归的一种。
 * 上界 = boundary 头 + 空行余量 + 44 字节 WAV 头 + 录音 + 尾部字段。 */
#define ASR_BODY_HEAD  256
#define ASR_BODY_TAIL  512
static u8 g_body[VOICE_CAP_BYTES + ASR_BODY_HEAD + ASR_BODY_TAIL];

/* 上一次发送的自检信息。真机出错时**必须能回答"我到底发了什么"** ——
 * 否则只能对着屏幕上一句服务端的"参数不合法"瞎猜（2026-10-22 就卡在这）。 */
static int  g_last_body_len;
/* 发请求前"内置 Key 被补回来"的次数。>0 说明有别处在抹 g_key。 */
static int  g_key_refilled;
static int  g_last_model_len;
static int  g_clamped;

int asr_last_body_len(void)  { return g_last_body_len; }
int asr_last_model_len(void) { return g_last_model_len; }
int asr_key_refilled(void)   { return g_key_refilled; }
int asr_last_clamped(void)   { return g_clamped; }

static char g_resp[4096];
static size_t g_resp_len;

static const char *asr_boundary(void) { return ASR_BOUNDARY; }

void asr_reset(void)
{
    g_provider[0] = '\0';
    g_key_cfg[0]   = '\0';
    g_key_groq[0]  = '\0';
    g_key_moark[0] = '\0';
    g_key_baidu[0] = '\0';
    g_secret_baidu[0] = '\0';
    g_baidu_https = false;
    /* ★ 2026-12-04：百度凭据**预填内置值**。这是"开放"的那一半 ——
     * 不写 asr.txt 也能按住 ZL 说话。
     * 为什么填在这里而不是在补 Key 那支：百度的鉴权是"AK+SK 换 token"，
     * 两步都要，而 asr_apply_key 的补 Key 逻辑只认单值 g_key。
     * 填在 reset 里，后面 asr_apply_key 算出来的 g_key 天然就是 AK，
     * 取 token 的分支（asr_baidu_token）也就能同时拿到 SK，不用额外接线。
     * asr.txt 的解析在 reset 之后跑，写 key_baidu= 会覆盖这里。 */
    if (ASR_BAIDU_AK[0] && ASR_BAIDU_SK[0]) {
        snprintf(g_key_baidu,    sizeof g_key_baidu,    "%s", ASR_BAIDU_AK);
        snprintf(g_secret_baidu, sizeof g_secret_baidu, "%s", ASR_BAIDU_SK);
    }
    g_btok[0] = '\0';
    g_btok_deadline = 0;
    /* 先填内置 Key；asr.txt 若给了 key 会覆盖它（见 asr_load 的解析）。
     * 这样"没配文件"= 用内置（能用），"配了文件"= 用用户的（更安全）。 */
    snprintf(g_key, sizeof g_key, "%s", ASR_BUILTIN_KEY);
}

/* 按当前服务商，把"生效 Key"算出来（g_key 是派生值）。
 *
 * 每次发请求前都会调一次 —— 因为**界面语言可能在两次录音之间被改掉**
 * （用户在设置屏切了语言），而"用哪一家"是跟着语言走的。不重算的话
 * 会出现"切了英文还在用国内那家 / 切回中文却拿着 groq 的 Key"。 */
static void asr_apply_key(void)
{
    const AsrDef *d = asr_current();
    const char *k;

    if (strcmp(d->name, "baidu") == 0) {
        /* 百度的"Key"其实是 API Key（换 token 用），真正的鉴权在 token。 */
        k = g_key_baidu;
    } else if (strcmp(d->name, "moark") == 0) {
        /* 模力方舟同样只认自己的令牌（它的令牌是 32 位十六进制，不是 sk-） */
        k = g_key_moark;
    } else if (strcmp(d->name, "groq") == 0) {
        /* 海外那家**必须**用它自己的 Key —— 内置那把是硅基流动的，它不认。
         * 没配就给空串：上层会老实说"没配语音 Key"，比拿错 Key 去换一个
         * 401 强得多（401 会把人引去"检查 Key 对不对"，而问题在"根本没配"）。 */
        k = g_key_groq;
    } else {
        k = g_key_cfg[0] ? g_key_cfg : ASR_BUILTIN_KEY;
    }
    if (strcmp(g_key, k) != 0)
        snprintf(g_key, sizeof g_key, "%s", k);
}

/* 这家在 asr.txt 里该写哪个键名。有内置 Key 的那家写 `key=`。 */
static const char *asr_key_name(const char *nm)
{
    if (nm && strcmp(nm, "moark") == 0) return "key_moark=";
    if (nm && strcmp(nm, "groq") == 0)  return "key_groq=";
    if (nm && strcmp(nm, "baidu") == 0) return "key_baidu=";
    return "key=";
}

/* 这家有没有**内置** Key。
 * 发请求前的"补 Key"兜底只能给这种 —— 给别家补等于拿别家的凭据去请求，
 * 服务端回 401/403，而屏上会把人引向"Key 不对"，真因是"这家根本没配"。 */
static int asr_has_builtin(const char *nm)
{
    /* 2026-12-04：内置 Key 已清空，这里的判断必须跟着变成"看有没有真值"。
     * 否则空串会被当成"补上了"，g_key_refilled 自增、日志写 key=1，
     * 实际发出去的却是一个没有 Authorization 的请求 —— 现象是 401，
     * 而日志会把人往"Key 被拒"上引。 */
    if (!ASR_BUILTIN_KEY[0]) return 0;
    return !nm || strcmp(nm, "siliconflow") == 0;
}

/* 按名字查表；找不到返回 NULL */
static const AsrDef *asr_find(const char *name)
{
    for (int i = 0; i < ASR_TABLE_N; ++i) {
        if (strcmp(name, kAsrTable[i].name) == 0)
            return &kAsrTable[i];
    }
    return NULL;
}

const AsrDef *asr_current(void)
{
    /* 1) asr.txt 显式写了 provider → 就是它（老行为，一个字节都不变） */
    if (g_provider[0]) {
        const AsrDef *d = asr_find(g_provider);
        if (d)
            return d;
    }

    /* 1.2) ★ 2026-10-25 用户定的分工：**中文走百度，英文/国外走 Groq**。
     *
     *   为什么按**界面语言**分：我们不知道你下一句要说什么话，界面语言是
     *   唯一稳定且"用户有意为之"的信号（他是自己在设置里选的）。
     *   两边都只在**配齐凭据**时才生效，缺一个就继续往下落，
     *   绝不会出现"选了百度、一按就说没配 Key"。
     *
     *   百度：个人 5 万次**永久**、国内直连、账户欠费也不会像硅基那样全 402。
     *   Groq：2000 次/日、每天 8 小时音频，不绑卡，超额只回 429 不扣费。 */
    if (uistr_lang() == 0 && g_key_baidu[0] && g_secret_baidu[0]) {
        const AsrDef *d = asr_find("baidu");
        if (d)
            return d;
    }
    if (uistr_lang() != 0 && g_key_groq[0]) {
        const AsrDef *d = asr_find("groq");
        if (d)
            return d;
    }

    /* 1.3) ★ 2026-11-18：**英文界面 + 只配了百度** 这一格以前是空的。
     *
     *   于是它一路往下落到 siliconflow，而硅基那把内置 Key 的额度早就没了
     *   （402），表现是"一按 ZL 就说没配 Key / 永远识别不出来"。
     *   百度对英文的识别率是不如 Groq，但"差一点"和"不可用"不是一个量级 ——
     *   有凭据就用它，把不可用降级成凑合能用。 */
    if (g_key_baidu[0] && g_secret_baidu[0]) {
        const AsrDef *d = asr_find("baidu");
        if (d)
            return d;
    }

    /* 1.5) **有模力方舟令牌就先走它**（国内直连、中文最强、每日免费 100 次）。
     *      放在 Groq 前面：Groq 的控制台在本机 403，注册那一步就断了。 */
    if (g_key_moark[0]) {
        const AsrDef *d = asr_find("moark");
        if (d)
            return d;
    }

    /* 2) 没写 → **有 Groq 的 Key 就走 Groq**（中英一视同仁）。
     *
     *    ★ 2026-10-24 用户拍板：「后面中文也不要用硅基流动了」。
     *    所以不再按界面语言分流 —— 语言只决定界面文字，不决定你说什么话。
     *
     *    ⚠️ 但必须**先检查 Key**。Groq 没有内置 Key（内置那把是硅基的），
     *    没配 `key_groq=` 就选 Groq 等于"一按 ZL 就报没配 Key"；
     *    硅基那把是多语言的、中文英文都能认 —— 宁可绕远，也不要"看起来坏了"。 */
    if (g_key_groq[0]) {
        const AsrDef *d = asr_find("groq");
        if (d)
            return d;
    }

    {
        const AsrDef *d = asr_find(ASR_DEFAULT_NAME);
        return d ? d : &kAsrTable[0];
    }
}

const char *asr_key(void) { return g_key; }

bool asr_set(const char *provider, const char *key)
{
    bool known = false;

    for (int i = 0; i < ASR_TABLE_N; ++i) {
        if (provider && strcmp(provider, kAsrTable[i].name) == 0)
            known = true;
    }
    if (!known)
        return false;                    /* 表里没有就**不 partial 生效** */

    /* 两处都写全，哪怕原串是空的 —— 留半截状态（provider 换了、key 没换）
     * 会变成"用 A 家的地址发 B 家的 Key"，那是最难归因的一种错。 */
    if (provider)
        snprintf(g_provider, sizeof g_provider, "%s", provider);
    else
        g_provider[0] = '\0';
    /* 存进"配置源"，再由 asr_apply_key 算出真正生效的那把 ——
     * 直接写 g_key 的话，切到 groq 再切回来就丢了硅基这把。 */
    g_key_cfg[0] = '\0';
    if (key)
        snprintf(g_key_cfg, sizeof g_key_cfg, "%s", key);
    asr_apply_key();
    return true;
}

bool asr_load_file(const char *path)
{
    FILE *f;

    if (!path)
        return false;

    /* ★ asr_reset() 必须在 fopen **之前**。
     *
     * 2026-10-17 用户实测「语音模块显示 Key 还没进去」，根因就是这一步
     * 原来的位置：asr_reset 原先放在 fopen 成功之后，于是**卡上没有
     * asr.txt 时直接 return，内置 Key 永远填不进去** ——
     * asr_transcribe 看到 g_key 是空串，只会回一句
     * 「没配语音 Key：建 SD:/3ds/aiconsole/asr.txt」。
     * 而"别人装上就能用"这个需求恰恰建立在**没有 asr.txt** 的机器上
     * （普通用户不会去建这个文件），等于内置 Key 对真实用户全部失效。
     *
     * 放在这里之后：没文件 = 内置 Key + 默认服务商（开箱能用）；
     * 有文件 = 文件覆盖（想换自己的 Key 就写 asr.txt）。 */
    asr_reset();

    f = fopen(path, "r");
    if (!f)
        return false;                    /* 没有配置文件：用内置的，不是错误 */

    /* **先全读完再统一生效** —— 一路读一路 set 的话，
     * provider 写在 key 后面（或反过来）就会把先读到那一项冲掉，
     * 变成"用 A 家的地址发 B 家的 Key"，而屏上只有"识别失败"四个字。 */
    char line[ASR_KEY_MAX + 48];
    char lp[24];
    char lk[ASR_KEY_MAX];

    lp[0] = '\0';
    lk[0] = '\0';

    while (fgets(line, (int)sizeof line, f)) {
        char *p = line;
        char *eq;
        char *val;
        size_t n;

        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p == '#' || *p == '\n' || *p == '\r' || !*p)
            continue;
        eq = strchr(p, '=');
        if (!eq)
            continue;

        *eq = '\0';
        val = eq + 1;
        n   = strlen(val);
        while (n && (val[n - 1] == '\n' || val[n - 1] == '\r'))
            val[--n] = '\0';

        if (strcmp(p, "provider") == 0)
            snprintf(lp, sizeof lp, "%s", val);
        else if (strcmp(p, "key") == 0)
            snprintf(lk, sizeof lk, "%s", val);
        /* 自定义端点（provider=custom）才用得上；别家写了也忽略。 */
        else if (strcmp(p, "base_url") == 0)
            snprintf(g_custom_base, sizeof g_custom_base, "%s", val);
        /* Azure 用：region=eastasia / chinaeast2；language=zh-CN / en-US */
        else if (strcmp(p, "region") == 0)
            snprintf(g_azure_region, sizeof g_azure_region, "%s", val);
        else if (strcmp(p, "language") == 0)
            snprintf(g_azure_lang, sizeof g_azure_lang, "%s", val);
        /* 海外那家的 Key（2026-10-24）。单独一个键，因为它和上面那把
         * **不能互相顶替**：一把硅基流动、一把 Groq，各自只认自己的。
         * 写在同一行（`key=`）会让中文和英文里必有一边用错 Key。 */
        else if (strcmp(p, "key_groq") == 0)
            snprintf(g_key_groq, sizeof g_key_groq, "%s", val);
        /* 模力方舟（国内默认那家）。令牌是 32 位十六进制，不是 sk- 开头。 */
        else if (strcmp(p, "key_moark") == 0)
            snprintf(g_key_moark, sizeof g_key_moark, "%s", val);
        /* 百度（2026-10-25）：两把，缺一不可。 */
        else if (strcmp(p, "key_baidu") == 0)
            snprintf(g_key_baidu, sizeof g_key_baidu, "%s", val);
        else if (strcmp(p, "secret_baidu") == 0)
            snprintf(g_secret_baidu, sizeof g_secret_baidu, "%s", val);
        /* 百度走 https（默认 http：http 端点回 keep-alive，连接能复用）。 */
        else if (strcmp(p, "baidu_https") == 0)
            g_baidu_https = (val[0] == '1' || val[0] == 'y' || val[0] == 'Y' ||
                             val[0] == 't' || val[0] == 'T');
        /* 别的键一律忽略：这个文件是给人手敲的，
         * 写坏一行不该让整个语音功能跟着哑掉。 */
    }
    fclose(f);

    /* 文件里**没写 key 行**时保留内置 Key（asr_reset 刚填的那个）。
     *
     * 原来这里传的是 `lk[0] ? lk : NULL`，而 asr_set 见 NULL 就把 key
     * 清成空串 —— 于是"asr.txt 里只写了 provider"的机器反而把内置 Key
     * 擦了，屏上照样一句"没配语音 Key"。没文件和没 key 行必须同罪：
     * 都退回内置的。
     *
     * ⚠️ 不能直接传 asr_key()：那个指针就是 g_key 本身，而 asr_set 里
     * 先 `g_key[0] = '\0'` 再 snprintf 拷贝 —— 传自己等于先把源清空
     * 再拷贝，结果一定是空串。必须先拷进局部缓冲。
     * （显式写 `key=` 空值也按"没写"处理：空 Key 没有任何用处，
     *   只会让语音彻底哑掉，不如退回内置的。） */
    char builtin[ASR_KEY_MAX];
    snprintf(builtin, sizeof builtin, "%s", asr_key());

    asr_set(lp[0] ? lp : NULL, lk[0] ? lk : builtin);
    return true;
}

/* ------------------------------------------------------------------
 * multipart 拼装
 * ---------------------------------------------------------------- */

static size_t put_str(char *p, size_t off, const char *s)
{
    size_t n = strlen(s);
    memcpy(p + off, s, n);
    return off + n;
}

static void put_le16(u8 *p, unsigned v)
{
    p[0] = (u8)(v & 0xFF);
    p[1] = (u8)((v >> 8) & 0xFF);
}

static void put_le32(u8 *p, unsigned long v)
{
    for (int i = 0; i < 4; ++i)
        p[i] = (u8)((v >> (8 * i)) & 0xFF);
}

/* 44 字节的 PCM16 / 单声道 / rate Hz WAV 头。 */
static void put_wav_hdr(u8 *p, unsigned long rate, unsigned long bytes)
{
    memcpy(p, "RIFF", 4);
    put_le32(p + 4, 36 + bytes);
    memcpy(p + 8, "WAVE", 4);
    memcpy(p + 12, "fmt ", 4);
    put_le32(p + 16, 16);        /* fmt chunk 长度 */
    put_le16(p + 20, 1);         /* PCM */
    put_le16(p + 22, 1);         /* 声道数 */
    put_le32(p + 24, rate);
    put_le32(p + 28, rate * 2);  /* 字节率 = rate × 声道 × 位宽/8 */
    put_le16(p + 32, 2);         /* 块对齐 */
    put_le16(p + 34, 16);        /* 位深 */
    memcpy(p + 36, "data", 4);
    put_le32(p + 40, bytes);
}

/* 尾部固定长度（model / language 两个字段 + 结束 boundary）。
 * 单独算一条是为了不联网就能量 body —— 见 asr_payload_probe。 */
static size_t asr_tail_len(const AsrDef *d)
{
    size_t n = 0;

    n += 64 + strlen(d->model) + 8 + 64;      /* model 字段 */
    if (d->lang)
        n += 64 + strlen(d->lang) + 8 + 64;   /* language 字段 */
    return n;
}

static size_t build_multipart(const AsrDef *d, const void *pcm, size_t n, u8 *body)
{
    char *p = (char *)body;
    char  b[128];
    size_t off = 0;

    snprintf(b, sizeof b, "--%s\r\n", asr_boundary());
    off = put_str(p, off, b);
    off = put_str(p, off,
                  "Content-Disposition: form-data; name=\"file\"; "
                  "filename=\"aiconsole.wav\"\r\n"
                  "Content-Type: audio/wav\r\n\r\n");

    put_wav_hdr((u8 *)p + off, 16360UL, (unsigned long)n);
    off += 44;
    memcpy(p + off, pcm, n);
    off += n;

    off = put_str(p, off, "\r\n");

    snprintf(b, sizeof b, "--%s\r\nContent-Disposition: form-data; "
                          "name=\"model\"\r\n\r\n", asr_boundary());
    off = put_str(p, off, b);
    off = put_str(p, off, d->model);
    off = put_str(p, off, "\r\n");

    if (d->lang) {
        snprintf(b, sizeof b, "--%s\r\nContent-Disposition: form-data; "
                              "name=\"language\"\r\n\r\n", asr_boundary());
        off = put_str(p, off, b);
        off = put_str(p, off, d->lang);
        off = put_str(p, off, "\r\n");
    }

    snprintf(b, sizeof b, "--%s--\r\n", asr_boundary());
    off = put_str(p, off, b);

    return off;
}

/* 不联网的拼装自检：一段 PCM 变成 body 要多少字节、装不装得下。
 *
 * 为什么值得单独做一条：**这段拼装出错了不会崩、也不会报"文件损坏"**，
 * 只会在真机上变成"识别失败，原因栏写 HTTP 400"。
 * 于是把它从网络依赖里剥出来，在 Azahar（那里麦克风和 ASR 都不可用）
 * 也能验到本地这一半是对的。 */
bool asr_payload_probe(size_t pcm_bytes, size_t *body_len)
{
    const AsrDef *d = asr_current();
    size_t need;

    if (pcm_bytes + 64 + 44 > sizeof g_body)
        return false;                 /* 缓冲不够：这是常数写错了 */
    need = 64 + 44 + pcm_bytes + asr_tail_len(d);
    if (need > sizeof g_body)
        return false;

    if (body_len)
        *body_len = need;
    return true;
}

/* 注意：这里返回的是**一整行 HTTP 头**（含 "Content-Type: " 前缀），
 * 不是光秃秃的 MIME 值。
 *
 * ★★ 2026-10-23 真机 bug（语音一直 HTTP 400）就出在这儿：
 *   这个函数的返回值被直接放进 hdrs[] 数组，而 httpx 把 hdrs[] 里每一项
 *   **原样**当作一条完整的头行交给 curl（curl 不校验格式，照发）。
 *   以前这里只返回 `multipart/form-data; boundary=xxx` —— **没有冒号**，
 *   于是真机发出去的请求头里多了一行畸形内容：
 *
 *       Authorization: Bearer sk-...
 *       multipart/form-data; boundary=aiconsoleboundary     ← 没有冒号
 *       Host: api.siliconflow.cn
 *
 *   服务端解析到那一行就知道报文坏了，直接 400。
 *
 *   为什么 PC 上一直测不出：PC 那套是 Python 脚本直接发请求（自己拼头，
 *   拼的是对的），**从没走过 asr.c + httpx.c 这条真路径**。
 *   这正是"复刻逻辑验的是复刻品，验不到被测代码"的典型。
 *
 *   所以前缀必须留在这里，别为了"语义干净"把它去掉。 */
const char *asr_content_type(void)
{
    static char buf[112];
    snprintf(buf, sizeof buf,
             "Content-Type: multipart/form-data; boundary=%s",
             asr_boundary());
    return buf;
}

/* ------------------------------------------------------------------
 * 响应解析：只要 {"text":"…"} 里的那段
 * ---------------------------------------------------------------- */

static size_t sink_body(const char *data, size_t len, void *user)
{
    (void)user;
    if (g_resp_len + len >= sizeof g_resp)
        len = sizeof g_resp - 1 - g_resp_len;
    memcpy(g_resp + g_resp_len, data, len);
    g_resp_len += len;
    g_resp[g_resp_len] = '\0';
    return len;
}

/* 找到 "text" 后面的 JSON 字符串。返回长度（0 = 没找到 / 语法不像）。 */
static size_t pick_text(const char *s, char *out, size_t cap)
{
    const char *k = "\"text\"";
    const char *p;

    if (!s)
        return 0;
    p = strstr(s, k);
    if (!p)
        return 0;
    p += strlen(k);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ':')
        ++p;
    if (*p != '"')
        return 0;

    size_t n = 0;
    ++p;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            ++p;
            if (*p == 'n') {
                out[n < cap - 1 ? n : cap - 1] = '\n';
                ++n;
            } else if (*p == 'u') {
                /* 3DS 上不做 UTF-8 转码也没法在屏上显示，
                 * 落一个 '?' 至少不会把后面整段吃掉 */
                if (n < cap - 1) out[n++] = '?';
            } else {
                if (n < cap - 1) out[n++] = *p;
            }
            ++p;
            continue;
        }
        if (n < cap - 1)
            out[n++] = *p;
        ++p;
    }
    out[n < cap ? n : cap - 1] = '\0';
    return n;
}

/* ==========================================================================
 * 百度短语音识别（另一套协议）
 *
 * 与 OpenAI 兼容那几家完全不同的三件事：
 *   ① 鉴权不是 Bearer Key，而是 **先换 access_token**（30 天有效）；
 *   ② 音频走 **raw POST**（参数在 URL query，body 就是 WAV 字节），
 *      不是 multipart、也不是 base64 —— 省掉的那 33% 体积在 3DS 的
 *      30KB/s 上行上是实打实的两秒；
 *   ③ 成功/失败看响应体里的 `err_no`，而不是 HTTP 状态码
 *      （参数错、音频坏，HTTP 也回 200）。
 * ========================================================================== */

static void put_u32le(u8 *p, unsigned v)
{
    p[0] = (u8)(v & 0xFF); p[1] = (u8)((v >> 8) & 0xFF);
    p[2] = (u8)((v >> 16) & 0xFF); p[3] = (u8)((v >> 24) & 0xFF);
}

static void put_u16le(u8 *p, unsigned v)
{
    p[0] = (u8)(v & 0xFF); p[1] = (u8)((v >> 8) & 0xFF);
}

/* JSON 里抠一个值（只处理不带反斜杠转义的简单值，够用）。
 * 数字与字符串都走这条：字符串去掉两边的引号，数字原样。 */
static int jpick(const char *s, const char *key, char *out, size_t cap)
{
    char        pat[48];
    const char *p;
    size_t      n = 0;

    if (!s || !out || cap < 2)
        return 0;
    out[0] = '\0';
    snprintf(pat, sizeof pat, "\"%s\"", key);
    p = strstr(s, pat);
    if (!p)
        return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p)
        return 0;
    ++p;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p == '"') {
        ++p;
        while (*p && *p != '"' && n + 1 < cap)
            out[n++] = *p++;
    } else {
        while (*p && *p != ',' && *p != '}' && *p != '\r' && *p != '\n'
               && n + 1 < cap)
            out[n++] = *p++;
    }
    out[n] = '\0';
    while (n && (out[n - 1] == ' ' || out[n - 1] == '\r' || out[n - 1] == '\n'))
        out[--n] = '\0';
    return (int)n;
}

/* 取 result 数组里的第一条（`"result":["文本"]`）。
 * 不直接用 pick_text 是因为字段名不同，而且 result 是数组。 */
static size_t pick_result(const char *s, char *out, size_t cap)
{
    const char *p;
    size_t      n = 0;

    if (!s || !out || cap < 2)
        return 0;
    out[0] = '\0';
    p = strstr(s, "\"result\"");
    if (!p)
        return 0;
    p = strchr(p, '[');
    if (!p)
        return 0;
    p = strchr(p, '"');
    if (!p)
        return 0;
    ++p;
    while (*p && *p != '"' && n + 1 < cap) {
        /* 百度会把标点原样返回，不需要反转义；真遇到 \" 也能过 */
        if (*p == '\\' && (p[1] == '"' || p[1] == '\\'))
            ++p;
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n;
}

/* 16360Hz → 16000Hz 重采样，并套上 44 字节 WAV 头。
 *
 * ★ 为什么会走到这一步：3DS 麦克风给的是 16360Hz（硬件离散档位之一），
 *   而百度只收 16000 / 8000。差 2.25% 看着无害，但服务端是按**声明值**
 *   校验的 —— 直接改成 16000 而不重采样，音频会被当成慢了 2.25%，
 *   识别率下降且没有报错；老老实实重采样才是对的。
 *   线性插值对语音足够（下一步就是 ASR 模型，不是重放给人听）。 */
static size_t baidu_wav(const s16 *in, size_t n_in, u8 *dst, size_t cap,
                        unsigned dst_rate)
{
    const unsigned SRC = 16360u;
    const unsigned DST = dst_rate ? dst_rate : 16000u;
    size_t         n_out, i;
    u8            *pcm = dst + 44;

    if (!in || n_in == 0 || cap < 64)
        return 0;
    n_out = (size_t)((unsigned long long)n_in * DST / SRC);
    if (44 + n_out * 2 > cap)
        return 0;

    for (i = 0; i < n_out; ++i) {
        /* 源位置 = i * SRC / DST（用整数算，避免浮点在 ARM11 上慢） */
        unsigned long long pos = (unsigned long long)i * SRC;
        size_t  k   = (size_t)(pos / DST);
        unsigned fr = (unsigned)(pos % DST);          /* 小数部分 / DST */
        int     a   = (k < n_in) ? in[k] : 0;
        int     b   = (k + 1 < n_in) ? in[k + 1] : a;
        int     v   = a + (int)(((long)(b - a) * (long)fr) / (long)DST);

        if (v > 32767)  v = 32767;
        if (v < -32768) v = -32768;
        put_u16le(pcm + i * 2, (unsigned)(u16)v);
    }

    /* RIFF/WAVE 头（44 字节，单声道 16bit） */
    memcpy(dst + 0, "RIFF", 4);
    put_u32le(dst + 4, (unsigned)(36 + n_out * 2));
    memcpy(dst + 8, "WAVE", 4);
    memcpy(dst + 12, "fmt ", 4);
    put_u32le(dst + 16, 16);
    put_u16le(dst + 20, 1);            /* PCM */
    put_u16le(dst + 22, 1);            /* 单声道 */
    put_u32le(dst + 24, DST);          /* 采样率 */
    put_u32le(dst + 28, DST * 2);      /* 字节率 */
    put_u16le(dst + 32, 2);            /* 块对齐 */
    put_u16le(dst + 34, 16);           /* 位深 */
    memcpy(dst + 36, "data", 4);
    put_u32le(dst + 40, (unsigned)(n_out * 2));
    return 44 + n_out * 2;
}

/* 换 access_token（缓存到快过期为止）。 */
static bool baidu_token(char *err, size_t cap)
{
    char   url[512];
    char   eb[96];
    char   ex[24];
    HxReq  req;
    long   http;
    long   secs = 2592000;

    if (!g_btok[0]) {
        /* 内存里没有 → 先看上次落盘的那把（重启后第一句话也能省一次换 token） */
        FILE *tf = fopen(BAIDU_TOK_PATH, "r");
        if (tf) {
            char tb[192];
            char db[32];
            if (fgets(tb, sizeof tb, tf) && fgets(db, sizeof db, tf)) {
                size_t n = strlen(tb);
                unsigned long long dl = strtoull(db, NULL, 10);
                while (n && (tb[n - 1] == '\n' || tb[n - 1] == '\r'))
                    tb[--n] = '\0';
                if (n > 0 && dl && osGetTime() < (u64)dl) {
                    snprintf(g_btok, sizeof g_btok, "%s", tb);
                    g_btok_deadline = (u64)dl;
                }
            }
            fclose(tf);
        }
    }
    if (g_btok[0] && g_btok_deadline && osGetTime() < g_btok_deadline)
        return true;

    snprintf(url, sizeof url,
             "https://aip.baidubce.com/oauth/2.0/token"
             "?grant_type=client_credentials&client_id=%s&client_secret=%s",
             g_key_baidu, g_secret_baidu);

    memset(&req, 0, sizeof req);
    req.url       = url;
    req.timeout_s = 12;
    req.follow    = false;
    req.persist   = false;          /* 30 天才一次，没必要占池子 */
    g_resp_len = 0;
    g_resp[0]  = '\0';
    eb[0]      = '\0';

    http = hx_perform(&req, sink_body, NULL, eb, sizeof eb);
    if (http < 0) {
        snprintf(err, cap, "换 token 没连上：%s", eb[0] ? eb : "网络错误");
        return false;
    }
    if (http != 200) {
        snprintf(err, cap, "换 token 收 HTTP %ld", http);
        return false;
    }
    if (!jpick(g_resp, "access_token", g_btok, sizeof g_btok)) {
        char why[80];

        why[0] = '\0';
        if (!jpick(g_resp, "error_description", why, sizeof why))
            jpick(g_resp, "error", why, sizeof why);
        snprintf(err, cap, "百度不认这组 Key：%s", why[0] ? why : "核对 key/secret");
        return false;
    }
    if (jpick(g_resp, "expires_in", ex, sizeof ex))
        secs = atol(ex);
    if (secs > 3600)
        secs -= 3600;                       /* 提前一小时过期，别卡边界 */
    g_btok_deadline = osGetTime() + (u64)secs * 1000ULL;
    {
        FILE *tf = fopen(BAIDU_TOK_PATH, "w");
        if (tf) {
            fprintf(tf, "%s\n%llu\n", g_btok,
                    (unsigned long long)g_btok_deadline);
            fclose(tf);
        }
    }
    return true;
}

static void baidu_transcribe(const AsrDef *d, const void *pcm, size_t bytes,
                             AsrResult *out)
{
    char   url[640];
    char   eb[96];
    char   num[24];
    size_t wlen;
    long   http;
    HxReq  req;

    if (!g_key_baidu[0] || !g_secret_baidu[0]) {
        snprintf(out->err, sizeof out->err,
                 "没配百度的 Key：asr.txt 里要 key_baidu= 和 secret_baidu= 两行");
        return;
    }

    /* ★ 2026-12-04（第三次）：**回到 16kHz，准确率优先**。
     *
     *   为了快，试过降到 8k（文件减半、识别从 4.3 秒掉到 2 秒多）。
     *   真机上识别率掉得很明显 —— 用户原话「听不懂我说的话」。8k 是
     *   电信级语音的采样率，对普通话短句本来就偏紧；省下的两秒换来
     *   反复重说，净亏。
     *
     *   所以定在 16k：4 秒左右的等待是 3DS 上行的物理上限，认了。
     *   这里和下面的 Content-Type rate 必须一致 —— 那是 3311 唯一的
     *   触发条件，改一个就得改两个。 */
    wlen = baidu_wav((const s16 *)pcm, bytes / 2, g_body, sizeof g_body, 16000u);
    if (!wlen) {
        snprintf(out->err, sizeof out->err, "音频重采样失败（太长？）");
        return;
    }
    g_last_body_len  = (int)wlen;
    g_last_model_len = -1;

    if (!baidu_token(eb, sizeof eb)) {
        snprintf(out->err, sizeof out->err, "%s", eb);
        return;
    }

    /* ★ 2026-10-25 实测纠正：**采样率不能放 URL**。
     *   放在 query 里服务端回 `err_no=3311 param rate invalid`；
     *   挪进 Content-Type（`audio/wav;rate=16000`）之后，
     *   同一个假 token 立刻变成 `err_no=3302 token 无效` ——
     *   也就是"参数全对，只差鉴权"。这条是拿真服务器试出来的，不是猜的。 */
    /* ★★ 2026-12-27：**走 http 而不是 https** —— 这是语音延迟最大的一块。
     *
     *   实测（同一天、同一把 AK/SK、同一个 wav）：
     *     https://vop.baidu.com/server_api  回 `Connection: close`
     *     http://vop.baidu.com/server_api   回 `Connection: keep-alive`，
     *       连续三次请求：0.30s → 0.20s → 0.12s（socket 真的被复用）
     *
     *   为什么这很要命：https 端每次都关连接，`req.persist = true` 的连接池
     *   对它形同虚设 —— 每说一句话都要重走 DNS + TCP + TLS(1.2) 握手。
     *   在 3DS 的 ARM11 上 mbedtls 握手是**秒级**的，真机旧日志里
     *   42KB 与 166KB 的请求耗时都是 ~5.3 秒（几乎与音频大小无关），
     *   就是这笔固定开销。换成 http 之后第二句起没有握手没有 DNS，
     *   只剩上传 + 百度处理。
     *
     *   代价：音频与 token 在公网是明文（Wi-Fi 链路本身仍是 WPA 加密）。
     *   想要 https 的安全边界，在 asr.txt 写 `baidu_https=1` 即可切回。
     *   ⚠️ 不要在 asr_url_of(d) 和这里改出两个不一致的地址：
     *      `asr_url_of(d)` 仍是编译期常量里的 https 那条。 */
    snprintf(url, sizeof url,
             "%s?cuid=aiconsole3ds&token=%s&dev_pid=1537&len=%u",
             g_baidu_https ? asr_url_of(d)
                           : "http://vop.baidu.com/server_api",
             g_btok, (unsigned)wlen);

    memset(&req, 0, sizeof req);
    req.url          = url;
    req.post_raw     = g_body;
    req.post_raw_len = wlen;
    /* ★ 2026-12-04：这行曾经是 `rate=8000` 而音频按 16000 重采样，
     *   声明与数据差一倍 -> `err_no=3311 PARAM_RATE_INVALID`。
     *   现在两边统一 16000，改采样率时务必同步改这里。 */
    req.content_type = "audio/wav;rate=16000";
    /* ★ 2026-12-04：录音上限 5s→12s，上传量跟着涨到 ~384KB。
     *   实测上行约 50 KB/s，8 秒左右才传得完，15 秒不够（会以 -28 收场，
     *   用户看到的是"识别失败"，其实是没传完就超时了）。 */
    req.timeout_s    = 30;
    req.follow       = false;
    req.add_cookies  = false;
    req.persist      = true;
    g_resp_len = 0;
    g_resp[0]  = '\0';
    eb[0]      = '\0';

    http = hx_perform(&req, sink_body, NULL, eb, sizeof eb);

    /* 与别家同一套兜底：网络层失败就用新连接再来一次（半死连接的坑）。 */
    if (http < 0) {
        g_retried = 1;
        g_resp_len = 0;
        g_resp[0]  = '\0';
        eb[0]      = '\0';
        req.persist = false;
        http = hx_perform(&req, sink_body, NULL, eb, sizeof eb);
    }
    hx_last_timing(&g_t_dns, &g_t_conn, &g_t_tls, &g_t_total);
    out->http = http;

    if (http < 0) {
        snprintf(out->err, sizeof out->err, "baidu：%s",
                 eb[0] ? eb : "网络错误");
        return;
    }
    if (http != 200) {
        snprintf(out->err, sizeof out->err, "baidu 收 HTTP %ld", http);
        return;
    }

    /* 百度**无论成败都回 200**，真正的结果在 err_no 里。
     * 不判这一条的话，"参数错/音频坏"会被当成"识别出空文本"。 */
    num[0] = '\0';
    if (jpick(g_resp, "err_no", num, sizeof num) && atoi(num) != 0) {
        char msg[80];

        msg[0] = '\0';
        jpick(g_resp, "err_msg", msg, sizeof msg);

        /* ★ 2026-11-13：把百度那几个码翻成人话。
         *   "request pv too much"（3305）这种原样印在屏上，
         *   用户只会以为是自己网不好 —— 实际是**账号侧没开通/没额度**，
         *   要去控制台领"短语音识别"的免费额度。这条踩过，别再让人去猜。 */
        {
            int code = atoi(num);

            if (code == 3301)
                snprintf(out->err, sizeof out->err, "百度：音频质量不行（太吵/太短）");
            else if (code == 3302)
                snprintf(out->err, sizeof out->err, "百度：Key 不对（key_baidu/secret_baidu）");
            else if (code == 3304)
                snprintf(out->err, sizeof out->err,
                         "百度：额度用完了\n去控制台领/买「短语音识别」额度");
            /* ★★ 3305 的正解：**应用没被授权给这个服务**。
             *
             *   2026-11-13 踩了两轮才定下来：
             *   ① 未授权时，短语音识别回的是 `3305 request pv too much` ——
             *      字面像限流，其实是"这个应用没有可用权限"，非常误导；
             *   ② 用户在控制台「应用授权」里勾上应用后，同一把 Key、同样的请求，
             *      连打三次（间隔 1.5 秒）全部 err_no=0 —— 所以**根本不是限流**。
             *   ③ 额度显示 5万/5万，也说明不是额度问题。
             *
             *   屏幕上必须直接说"去授权"，否则用户会去查网络、查 Key、查额度，
             *   一圈都查不到点子上（我自己就误判过两次）。 */
            else if (code == 3305)
                snprintf(out->err, sizeof out->err,
                         "百度：应用没授权这个服务\n控制台→应用授权→勾上你的应用");
            else if (code == 3307)
                snprintf(out->err, sizeof out->err, "百度：音频太长（限 60 秒）");
            else if (code == 3309)
                snprintf(out->err, sizeof out->err, "百度：音频是空的");
            else
                snprintf(out->err, sizeof out->err, "百度 err_no=%d %s",
                         code, msg[0] ? msg : "");
        }
        return;
    }

    {
        size_t tlen = pick_result(g_resp, out->text, sizeof out->text);

        out->text_len = (int)tlen;
        out->truncated = (tlen > 0 && strlen(out->text) == ASR_TEXT_MAX - 1);
        out->ok = (tlen > 0);
        if (!out->ok)
            snprintf(out->err, sizeof out->err, "百度没返回识别结果");
    }
}

/* ---- Azure 语音 ---------------------------------------------------------
 *
 * 协议就三步：raw wav 当 body、一个订阅头、回包拿 DisplayText。
 *
 * ★ 为什么用 baidu_wav() 造 wav：那个函数本来就是"PCM → 16k 单声道 wav"，
 *   而 Azure 要的正好是同一个东西。**名字里带 baidu 不代表它只能给百度用** ——
 *   当初只是先给百度写的，功能是通用的。省一份重复实现，也少一处会不一致的地方。
 *
 * ★ 域名跟 region 走：
 *     chinaeast2 / chinanorth2 …  →  {region}.stt.speech.azure.cn    （世纪互联）
 *     其它（eastasia / westus …） →  {region}.stt.speech.microsoft.com
 *   这就是"境内外都能用"的全部代价：改一行 region。
 */
static void azure_transcribe(const AsrDef *d, const void *pcm, size_t bytes,
                             AsrResult *out)
{
    static char        url[224];
    static char        hdr_key[ASR_KEY_MAX + 40];
    static const char *hdrs[3];
    static char        eb[ASR_ERR_MAX];
    HxReq  req;
    size_t wlen;
    long   http;

    (void)d;

    if (!g_key[0]) {
        snprintf(out->err, sizeof out->err,
                 "没配 azure 的 Key：asr.txt 加 key=（Azure 门户里的密钥 1）");
        return;
    }

    wlen = baidu_wav((const s16 *)pcm, bytes / 2, g_body, sizeof g_body, 16000u);
    if (!wlen) {
        snprintf(out->err, sizeof out->err, "音频封装失败（太长？）");
        return;
    }
    g_last_body_len  = (int)wlen;
    g_last_model_len = -1;

    snprintf(url, sizeof url,
             "https://%s.stt.speech.%s/speech/recognition/conversation"
             "/cognitiveservices/v1?language=%s&format=simple",
             g_azure_region,
             strncmp(g_azure_region, "china", 5) == 0 ? "azure.cn"
                                                      : "microsoft.com",
             g_azure_lang);

    snprintf(hdr_key, sizeof hdr_key, "Ocp-Apim-Subscription-Key: %s", g_key);
    hdrs[0] = hdr_key;
    hdrs[1] = NULL;

    memset(&req, 0, sizeof req);
    req.url          = url;
    req.post_raw     = g_body;
    req.post_raw_len = wlen;
    req.content_type = "audio/wav; codecs=audio/pcm; samplerate=16000";
    req.headers      = hdrs;
    req.timeout_s    = 30;          /* 同上：12 秒音频上传需要更长的窗口 */
    req.follow       = false;
    req.add_cookies  = false;
    req.persist      = true;

    g_resp_len = 0;
    g_resp[0]  = '\0';
    eb[0]      = '\0';

    http = hx_perform(&req, sink_body, NULL, eb, sizeof eb);
    if (http < 0) {                     /* 半死连接：换新连接再来一次 */
        g_retried  = 1;
        g_resp_len = 0;
        g_resp[0]  = '\0';
        eb[0]      = '\0';
        req.persist = false;
        http = hx_perform(&req, sink_body, NULL, eb, sizeof eb);
    }
    hx_last_timing(&g_t_dns, &g_t_conn, &g_t_tls, &g_t_total);
    out->http = http;

    if (http < 0) {
        snprintf(out->err, sizeof out->err, "azure：%s", eb[0] ? eb : "网络错误");
        return;
    }
    if (http == 401 || http == 403) {
        snprintf(out->err, sizeof out->err,
                 "azure 拒了 Key（HTTP %ld）\n检查 key= 与 region= 是否同一朵云",
                 http);
        return;
    }
    if (http != 200) {
        snprintf(out->err, sizeof out->err, "azure 收 HTTP %ld", http);
        return;
    }

    /* ★ Azure 的"没听清"也是 200：真正的结果在 RecognitionStatus 里。
     *   不判这条会把 NoMatch 当成"识别出空文本"，让人以为录音坏了。 */
    {
        char st[32];

        st[0] = '\0';
        (void)jpick(g_resp, "RecognitionStatus", st, sizeof st);
        if (st[0] && strcmp(st, "Success") != 0) {
            snprintf(out->err, sizeof out->err, "azure：%s（没听清）", st);
            return;
        }
    }

    {
        size_t tlen = pick_result(g_resp, out->text, sizeof out->text);

        out->text_len = (int)tlen;
        out->truncated = (tlen > 0 && strlen(out->text) == ASR_TEXT_MAX - 1);
        out->ok = (tlen > 0);
        if (!out->ok)
            snprintf(out->err, sizeof out->err, "azure 没返回识别结果");
    }
}

void asr_transcribe(const void *pcm, size_t bytes, AsrResult *out)
{
    const AsrDef  *d;
    static char    auth[ASR_KEY_MAX + 32];
    static const char *hdrs[3];
    static char    errb[ASR_ERR_MAX];
    HxReq          req;
    long           http;
    size_t         n;
    size_t         tlen;

    memset(out, 0, sizeof *out);
    out->http  = -1;

    /* ★ 发之前重算一次生效 Key（2026-10-24）。
     *   "用哪一家"跟着界面语言走，而语言可能在上次录音之后被改过
     *   （用户在设置屏切了语言），所以不能只在 asr_set 那一刻算一次。 */
    asr_apply_key();
    d = asr_current();          /* 后面的兜底与文案都要知道"当前是哪一家" */
    out->bytes = (int)bytes;

    if (!pcm || bytes < 2) {
        snprintf(out->err, sizeof out->err, "没有音频");
        return;
    }
    /* ★ 防御：VOICE_CAP_BYTES 是 voice.c 的输出上限，但**不要靠它保证**。
     *   build_multipart 里的 put_str/memcpy 都没有边界检查，
     *   一旦这里拿到更大的 bytes，就会直接写穿 g_body ——
     *   而后果是发出一个长度与内容不符的 body，服务端只会说"参数不合法"，
     *   让人以为是接口用法错了。宁可截断并如实记一笔。 */
    if (bytes > (size_t)VOICE_CAP_BYTES) {
        g_clamped = 1;
        bytes = (size_t)VOICE_CAP_BYTES;
    }
    /* 百度是另一套协议（token + raw POST + err_no），不共用 multipart 那条路。
     * 放在这里而不是函数开头：上面的"没音频/太长"两道防御对它同样适用。 */
    if (d && d->kind == ASR_KIND_BAIDU) {
        baidu_transcribe(d, pcm, bytes, out);
        return;
    }
    if (d && d->kind == ASR_KIND_AZURE) {
        azure_transcribe(d, pcm, bytes, out);
        return;
    }

    /* ★★ 2026-10-23：**发请求前最后一道保底**。
     *
     *   真机日志（status.txt）里有这么一串，而且每次按住 ZL 都是它：
     *       voice: begin
     *       voice: captured ms=1711 bytes=55998 rms=25 sent=55998
     *       voice: asr provider=siliconflow model=... bytes=55998 key=0
     *       voice: fail http=-1 没配 ASR Key（看 asr.txt）
     *
     *   也就是说：**麦克风是好的、ZL 是好的、录音也录到了**，
     *   只是 g_key 在发请求那一刻是空的 —— 请求根本没发出去（http=-1）。
     *
     *   正常路径上 asr_reset() 会把 ASR_BUILTIN_KEY 填进去（它在
     *   asr_load_file 的第一行），所以"key 为空"说明有别的东西把它抹了。
     *   具体是谁，现有日志判不出来（fopen 成败、解析到几行都没记）。
     *
     *   但**不管是谁抹的，用户不该看到"没配 Key"** ——
     *   内置 Key 的整个意义就是"开箱能用"。所以在发请求前再确认一次：
     *   空就补回来。这不是掩盖 bug，是把底线焊死；真要追责，
     *   下面那条 app_note 会把"补过几次"记进 status.txt。 */
    if (!g_key[0]) {
        /* ★ 只有"有内置 Key 的那家"才能补（2026-10-24 修）。
         *
         *   Groq 没有内置 Key，它的空是**正确状态**（用户没配 key_groq）。
         *   以前这里不分服务商地 asr_reset()，等于把内置的硅基 Key 塞进 g_key，
         *   然后拿硅基的凭据去请求 Groq —— 服务端回 403，屏上又写"Key 被拒"，
         *   把人往"换 Key"上引，而真因是"这家根本没配 Key"。
         *
         *   另外 asr_reset() 会连 g_key_cfg / g_key_groq 一起清空 ——
         *   补一次就把用户配的 Key 忘了。所以只补生效值，不动配置源。 */
        if (asr_has_builtin(d ? d->name : NULL)) {
            snprintf(g_key, sizeof g_key, "%s", ASR_BUILTIN_KEY);
            g_key_refilled++;
        }
    }

    /* ★ custom（局域网那台电脑）通常不需要 Key：它是自己家的服务。
     *   所以这一支要放行 —— 否则用户配好了 base_url，屏上还在说"没配 Key"，
     *   而那个 Key 本来就没必要有。 */
    if (g_key[0] || (d && d->name && strcmp(d->name, "custom") == 0)) {
        /* 有 Key 或走自定义端点：继续 */
    } else if (!g_key[0]) {
        /* ★ 必须把**路径和格式**说全。"没配 ASR Key（看 asr.txt）"只说了一半：
         *   用户不知道 asr.txt 该放哪、里面写什么，而本 App **没有配置语音
         *   Key 的界面**（对话的 Key 在 key.txt / 服务目录里，语音是另一份），
         *   于是这句提示等于"你自己去猜"。2026-10-10 真机反馈的"连不上"
         *   很可能就是这一支 —— 卡上压根没有这个文件。
         *
         * ⚠️ out->err 只有 ASR_ERR_MAX(96) 字节，**写完要数字节**：
         *   超了 snprintf 会截断，而半截提示比"没连上"更难懂。
         *   本句 UTF-8 实测 83 字节（中文 3 字节/字），留 13 字节余量。 */
        if (d && !asr_has_builtin(d->name))
            snprintf(out->err, sizeof out->err,
                     "没配 %s 的语音 Key：asr.txt 加 %s…",
                     d->name, asr_key_name(d->name));
        else
            snprintf(out->err, sizeof out->err,
                     "没配语音 Key：建 SD:/3ds/aiconsole/asr.txt"
                     "（provider=siliconflow + key=…）");
        return;
    }

    memset(&req, 0, sizeof req);

    d = asr_current();
    n = build_multipart(d, pcm, bytes, g_body);
    g_last_body_len  = (int)n;
    g_last_model_len = d && d->model ? (int)strlen(d->model) : -1;

    snprintf(auth, sizeof auth, "Authorization: Bearer %s", g_key);
    hdrs[0] = auth;
    hdrs[1] = asr_content_type();
    hdrs[2] = NULL;

    req.url          = asr_url_of(d);
    req.post_raw     = g_body;
    req.post_raw_len = n;
    req.headers      = hdrs;
    /* 12 秒，别再往长了给。
     * 这是**阻塞在主循环里**的请求，超时期间整个界面一帧都动不了：
     * 25 秒的时候，用户按完 ZL 之后对着一块冻住的屏干等半分钟，
     * 观感就是"按了没反应 / 坏了"。卡在模拟器里跑回归时也会因此
     * 把后面所有脚本步骤一起拖掉（一帧只 tick 一次，wait N 帧
     * 实际要 N/帧率 + 阻塞时长）。12 秒足够一次 ASR 往返，
     * 超时了就明说"没连上"，别让读者猜。 */
    /* 9 秒：真机上"连接阶段卡住"和"上传到大半卡住"都会以 -28 收场，
     *   而这段时间界面是**冻住**的。9 秒还能接受，12 秒已经明显像死机。
     *   失败后还有一次重连重试（见下），所以单趟不需要给太长。 */
    req.timeout_s    = 9;
    req.follow       = false;
    req.add_cookies  = false;
    req.on_new_response = NULL;
    /* ★★ 2026-10-24：**让这条请求的连接留下来**。
     *
     *   原来每按一次 ZL 都是 curl_easy_init → perform → cleanup，
     *   等于每句话都要重走 DNS + TCP + TLS 1.2 三次握手；
     *   在 ARM11 上跑 mbedtls 做完整握手是**秒级**的，而且正好落在
     *   "说完话等出字"那一瞬间，主观上就是"这破机器好慢"。
     *   语音请求天生适合复用：一次一条、发完就闲、主机永远不变。 */
    req.persist      = true;

    g_resp_len = 0;
    g_resp[0]  = '\0';
    errb[0]    = '\0';

    g_retried  = 0;
    http = hx_perform(&req, sink_body, NULL, errb, sizeof errb);

    /* ★★ 2026-10-25：**网络层失败就换一条新连接再试一次**。
     *
     *   长连接复用有个代价：对端把空闲连接关掉之后，我们手里那条是"半死"的。
     *   curl 往它里面写请求**可能返回成功**（进了发送缓冲），然后一直等响应
     *   直到超时 —— 真机上表现就是"按住 ZL，界面冻十几秒，最后说超时"。
     *   更坑的是：这种失败与"网络真的不通"报的是同一个 -28，
     *   但处置完全相反（前者重连就好，后者重连一万次也没用）。
     *
     *   所以这里只重试**一次**，并且**强制新连接**（persist=false）：
     *   最坏情况从"每条都卡满超时"变成"卡一次超时 + 一次正常往返"。
     *   若第二次还是失败，那就是真连不上，照实报。 */
    if (http < 0) {
        g_retried  = 1;
        g_resp_len = 0;
        g_resp[0]  = '\0';
        errb[0]    = '\0';
        req.persist   = false;      /* 不碰池子里的任何连接 */
        http = hx_perform(&req, sink_body, NULL, errb, sizeof errb);
    }

    /* 记下这一趟的三段耗时（DNS/TCP/TLS）。**判据要能被复核**：
     * 第二次按住 ZL 时，这三项应当明显变小 —— 变小才是真的复用了连接。
     * 这里只存数，不打印：shared/ 层不依赖 UI 的 app_note，由调用方
     * （sc_chat.c 的语音分支）读出来写进 status.txt。 */
    hx_last_timing(&g_t_dns, &g_t_conn, &g_t_tls, &g_t_total);

    if (http < 0) {
        /* ★ 这里必须把**是哪一家**和**哪一步**说清楚。
         *
         * 早先只说"没连上：curl -28"。2026-10-07 真机上用户报的就是
         * 「无法连接」，而他卡上 asr.txt 配的是 provider=openai ——
         * 那家在当前网络下 **TCP 直接超时**，所以永远连不上。
         * 只报"没连上"的话，排查方向必然跑到"是不是网络坏了 / 要不要
         * 开代理"，而真因是**服务商选错了**。两个方向的处置完全相反。
         *
         * -28 是 curl 的超时；用它加上 provider 名就能一句话定位：
         *   「连不上 openai（网络超时 · 换 siliconflow 或换网络）」。 */
        const AsrDef *d = asr_current();
        int   timedout = (http == -28);
        int   is_openai = d && !strcmp(d->name, "openai");

        out->http = http;
        /* out->err 只有 ASR_ERR_MAX(96) 字节 —— 句子要短。
         * 长句会被截成半截，而半截提示比"没连上"更难懂。 */
        if (is_openai && timedout)
            snprintf(out->err, sizeof out->err,
                     "openai 连不上（超时）· 请改用 siliconflow");
        else if (timedout) {
            /* ★★ 2026-10-25：超时也分三种，用户要做的事完全不同 ——
             *   ① DNS/TCP 没通（conn≈0）      → 查 Wi-Fi / 换 DNS
             *   ② 连上了但 TLS 没握完（tls≈0）→ 多半是对端或中间设备掐 TLS
             *   ③ 都通了，卡在传输/等响应     → 包太大或服务端慢，不是"没网"
             *   以前一律写"检查 Wi-Fi"，第 ③ 种会让人白折腾网络。
             *   判据用**实测的三段耗时**（hx_last_timing 拿到的），不猜。 */
            const char *nm = (d && d->name) ? d->name : "服务商";

            if (g_t_conn < 0.05f)
                snprintf(out->err, sizeof out->err, "%s 连不上（DNS/TCP 不通）", nm);
            else if (g_t_tls < 0.05f)
                snprintf(out->err, sizeof out->err, "%s TLS 握手失败（网络能通）", nm);
            else
                snprintf(out->err, sizeof out->err, "%s 传输超时（已连上）%s", nm,
                         g_retried ? " · 已重试" : "");
        }
        else
            snprintf(out->err, sizeof out->err, "%s：%s",
                     (d && d->name) ? d->name : "服务商",
                     errb[0] ? errb : "curl 失败");
        return;
    }

    out->http = http;
    if (http != 200 && http != 201) {
        /* 服务商回了错误码 —— 那一多半是 **Key 不对或没配**，
         * 与"连不上"是完全不同的处置（一个改配置，一个查网络）。
         * 把 curl 的原因一并带出去，用户才不用去猜。 */
        const AsrDef *d = asr_current();
        const char  *nm = (d && d->name) ? d->name : "服务商";

        /* ★ 错误文案必须区分"Key 被拒"(401/403) 和"别的错"(400/404/5xx)。
         *
         *   早先这里对**任何**非 200 都写"（多半 Key 不对）"。2026-10-22 实测证明这句
         *   会把人带偏：同一个内置 Key、同一个模型，在 PC 上打该接口是 **HTTP 200**
         *   （{"duration":1.2,"text":"",...}）—— Key 与模型都是好的。
         *   于是真机上一旦出错，用户被指向"换 Key"，而真正的原因（音频格式、
         *   multipart 拼装、TLS）根本没被看见。
         *
         *   现在：401/403 才说 Key；其它码把**服务端原话**的前 100 字节带出来。
         *   服务端几乎总会回一句人能读的 JSON（{"code":...,"message":"..."}），
         *   那比我们猜一句有用得多。 */
        if (http == 401 || http == 403) {
            /* ⚠️ out->err 只有 96 字节。原来那句（"…写一行 key=你的Key（硅基流动）
             *   覆盖内置 Key"）展开后 120 字节以上，**每次都被截成半句** ——
             *   用户看到的就是"siliconflow 拒绝了 Key（HTTP 401）。可在 SD:/3ds/ai"。
             *   现在压短，并给出**当前这一家**该写哪个键。 */
            snprintf(out->err, sizeof out->err,
                     "%s 拒绝了 Key（HTTP %ld）。asr.txt 写 %s",
                     nm, http,
                     asr_key_name(nm));
        } else {
            char detail[120];
            size_t n = g_resp_len < sizeof detail - 1 ? g_resp_len : sizeof detail - 1;

            memcpy(detail, g_resp, n);
            detail[n] = '\0';
            for (n = 0; detail[n]; ++n)          /* 折成一行的效果：换行换成空格 */
                if (detail[n] == '\n' || detail[n] == '\r') detail[n] = ' ';
            if (n > 100) { detail[100] = '\0'; }

            snprintf(out->err, sizeof out->err, "%s 收 HTTP %ld：%s",
                     nm, http, n ? detail : "(服务端没给内容)");
        }
        return;
    }

    tlen = pick_text(g_resp, out->text, sizeof out->text);
    out->text_len = (int)tlen;
    out->truncated = (tlen > 0 && strlen(out->text) == ASR_TEXT_MAX - 1);
    out->ok = (tlen > 0);
    if (!out->ok)
        snprintf(out->err, sizeof out->err, "响应里没有 text");
}
