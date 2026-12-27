/*
 * ota.h -- 远程升级（离线包通道 + 校验 + 安装）
 *
 * 六条护栏见 设计规划.md §4.8，这里对应到代码：
 *   G1 更新源是编译期常量 kUpdateBase[]，不进 config.json
 *   G2 manifest 里只有文件名，没有 http 地址
 *   G3 version_code 必须严格递增（ota_compare）
 *   G4 size + sha256 双重校验，不符就丢弃（ota_verify_one）
 *   G5 写盘走 .tmp + rename
 *   G6 安装永远要人按允许 —— 那是 UI 的事（sc_update.c 的下屏只有两个按钮）
 *
 * 为什么先做**离线包通道**：
 *   1. 它本身就是有用的功能：在电脑上下载好更新包丢进卡，3DS 直接装。
 *   2. 它是可验收的。模拟器里没有网络，在线检查只能验到"连不上"；
 *      而"解析 -> 比较 -> 校验 -> 安装"这条主链路，离线通道能完整跑一遍。
 *   3. 在线下载只是换一个"manifest 从哪来"，后面的逻辑完全复用。
 *
 * ★★ 2026-10-24：**在线通道的网络层换掉了**。
 *   原来走 libctru 的 httpc，而 httpc/sslc 只到 TLS 1.1 —— 阿里云 OSS 现在
 *   只收 TLS 1.2，所以"检查更新"在真机上永远连不上（这条以前被记成了
 *   "3DS 老 TLS 连不上现代站点"，其实是我们选错了客户端）。
 *   现在跟聊天/语音一样走 curl + mbedtls（httpx.c，TLS 1.2 + 内嵌 CA），
 *   而且**恢复了证书与主机名校验**——httpc 时代因为 3DS 没有根证书库，
 *   只能 SSLCOPT_DisableVerify 关掉，那才是真正的弱点。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

/* 当前版本。G3 就是拿它跟 manifest 里的 version_code 比。
 * 改这里时记得同步 tools/make_update.py 的 --code 起点，别发出降级包。
 *
 * 0.99.6（2026-10-24）：
 *   · **每个任务一份对话历史**：切任务/建任务，上屏立刻换成那个任务的内容，
 *     切回来还是原样（原来是全局一份，换项目在屏幕上等于什么都没发生）
 *   · 任务行右端加「×」删除键（只剩一个任务时是禁用态）
 *   · 键位重排：发送挪到「键盘」格 `Y`，第 0 格 `A` 改这一行的值，
 *     `SELECT` 换短语在任何格子都能用；十字键左右切格子、摇杆滚上屏
 *   · 最下行操作指引改成轮播（一屏放不下整套键位）
 *   · 修：按住 ZL 说话时采样没被搬进来，松手永远判「太短」
 *   · 修：面板格的页脚没人画，屏上是上一帧的残留像素
 *   · 修：从键盘格发出的消息只画了占位、请求根本没出去
 *
 * 0.99.4（2026-10-21）：
 *   · **对话历史不再丢**：落盘从"打开即清空再整份重写"改成追加写；
 *     用户那句话一发出就落盘；恢复时保留最新的（原来留的是最旧的）
 *   · 模型手册增加英文版（AGENT.en.md），界面切英文时自动使用
 *   · 下屏滑轨（工作台）：键盘 / 项目 / 文件 / 浏览
 *   · 拼音输入法（自建词表 + 候选翻页）
 *   · 可变主题色（8 色，设置屏下屏可触摸）
 *   · 修 B-08/B-09/B-10/B-11 与若干 S 类缺陷
 *
 * 0.99.2（2026-10-18）：
 *   · 修「没有 asr.txt 时内置语音 Key 不生效」（asr_reset 移到 fopen 前）
 *   · 思考强度从设置屏搬到对话页（录入凭据屏仍留入口，值不锁）
 *   · 对话页加上下文用量环 + 点击弹窗
 *
 * 0.99.21（2026-12-20）：
 *   · 修：下载后安装链路的容量/时长瓶颈 —— file.fetch 下载上限从 16MB 抬到
 *     与 .cia 安装上限同一个数（PKG_CIA_MAX_BYTES = 3800MB）；netdl 超时按
 *     上限放宽并加低速中止（<1KB/s 持续 90s 判卡死）；Sink 上限比较改成
 *     不回绕写法。原来几百 MB 的 ROM 下到 16MB 就中止，根本走不到安装。
 *   · 修：pkg_install_cia 的 int sz / long sent 在 >2GB 溢出，改 long long / u64
 *     与 %lld/%llu；安装块 4KB→64KB；确认屏大小显示同步 %lld。
 *   · 新：file.fetch install=1 下载前先验后缀（只认 .cia/.3dsx），其他后缀
 *     直接拒绝不再白下一场；手册同步（.cia 大文件、CIA 形态要求）。
 *
 * 0.99.20（2026-12-20）：
 *   · 改：插件页改成"插件"视角 —— 固定两行内置插件：AI 操控员 / 翻译插件，
 *     各进详情页可安装/停用并删除、各自设置页、各自说明；外部文件仍可开关。
 *   · 新：AI 操控员独立设置页（模型 / 接口 / 任务，写 agent.ini + agent_task.txt），
 *     翻译插件继续用 plugin.ini —— 两个插件设置文件完全分开不冲突。
 *   · 改：Luma 的 default.3gx 只有一槽：启用一个内置插件会顶掉另一个（状态写明）；
 *     外部 default.3gx 会被改名 .off 保留。翻译插件也内嵌进程序。
 *
 * 0.99.19（2026-12-20）：
 *   · 新：插件页可一键开关 Luma 插件加载器（改 luma/config.ini 的 [rosalina]
 *     plugin_loader_enabled，写前备份 luma_config.bak，重启生效）。
 *   · 新：内置「AI 操控员」3gx（构建期内嵌）：插件页第二行按 A 安装/重装到
 *     luma/plugins/default.3gx；已有的非内置 default.3gx 改名 .off 保留。
 *   · 编：插件页列表前两行固定为加载器+内置插件（文件项最多 7 条）。
 *
 * 0.99.18（2026-12-20）：
 *   · 新：动作 file.mkdir（建文件夹）—— 裸名字落沙箱 out/；L4/L5 可给 sdmc:/
 *     绝对路径（缺的上级一并建好），已存在返回「已经存在」，同名文件不覆盖。
 *   · 改：手册/安全等级提示/使用手册同步加入 file.mkdir，决策表补「建文件夹」；
 *     file.write 手册补一句「绝对路径缺的上级目录会自动建好」。
 *
 * 0.99.17（2026-12-20）：
 *   · 新：file.write 写出的 HTML 在对话里显示成**代码框**（文件名头行 +
 *     「▶ 运行」），重启恢复历史时也会从 [[ACT:...]] 重建（不再露出原始标记）。
 *   · 新：摇杆/滚动让代码框头行完整落在阅读区时，下屏页眉出现可点的
 *     「▶ 运行」按钮 —— 点它下屏直接切到「浏览」格打开这份页面；
 *     滚走则上下两颗一起消失（上屏上不了手，所以可点的放在下屏）。
 *   · 改：L5 下动作**直接执行**、不再弹确认屏（白名单/校验/审计照旧，
 *     执行完自动续跑）；L4 及以下保持确认屏。
 *   · 改：手册同步（HTML 代码框/运行按钮、L5 免确认）；新增验收趟 HC / LV。
 *
 * 0.99.16（2026-12-18）：
 *   · 新：「浏览」格自动打开 AI 做出来的 HTML —— 切进「浏览」格时打开
 *     out/ 里最新的 .html/.htm（不用先去「文件」格按 A）；file.write 写的
 *     绝对路径（L4/L5）也认；浏览格按 Y 可重读最新；从「文件」亲手点的
 *     文档在有更新的 HTML 之前不会被抢。
 *   · 改：「浏览」页的正文由单行（超宽被截）改成折行绘制；HTML 单行上限
 *     200→512 字节、192 行上限（AI 写的整页 HTML 不再被截在半句）。
 *   · 改：切滑轨格统一做刷新（十字键切进「文件」也会重扫，AI 刚写的文件
 *     当场列得出来）。
 *
 * 0.99.15（2026-12-18）：
 *   · 修：思考强度「高」原来发的是 reasoning_effort=high —— 那正是 DeepSeek 的
 *     默认档（medium 也被服务端映射成 high），等于「中」「高」同一档，"max"
 *     从来没发过。现在按家分表：DeepSeek/方舟 低 low / 中 high / 高 max；
 *     Qwen 低 low / 中 medium / 高 xhigh；OpenAI 标准 low / medium / high。
 *   · 修：思考预算 max_tokens（700/1000/1300 → 1000/2200/5000）；流式超时按
 *     档位加长（高 120→300 秒；等待期有秒表、B 可取消）。
 *   · 改：file.write 内容上限 512 → 8192 字节，回复缓冲 2KB → 12KB，非流式
 *     响应缓冲 8KB → 32KB —— 能写 HTML / JS / 配置等完整文件（不再"只能 TXT"）。
 *   · 改：system 每次带上「安全等级」一行（L5 直说可直接写 sdmc:/ 绝对路径）；
 *     手册同步：删掉"别指望它放代码"、改 8192、补 HTML 示例与等级说明。
 *   · 修：file.rename 校验原来只认裸文件名（绝对路径被拦）—— 与其它 file.* 对齐。
 *
 * 0.99.14（2026-12-18）：
 *   · 新：「选项」面板第 6 行「回到底部」—— 一键把上屏对话滚到最新
 *     （按 A 或直接点它；值列显示「已在最新 / 按 A 跳到最新」）。
 *   · 修：思考（请求进行中）时十字键没反应、下屏动不了 —— 请求心跳里
 *     接上"十字键管下屏"（←/→ 切格、↑/↓ 选行）；选项格还接了 A 与触摸
 *     （键盘/项目/文件/浏览格的 A/Y 仍不碰：那里按 A 可能等于发送/安装/删任务）。
 *   · 改：心跳驱动从 curl 进度回调（没数据时最慢 ~1 秒一次）换成
 *     httpx 的 multi 接口 20ms 短轮询 —— 按一下十字键 ~100ms 不会被采样
 *     漏掉；摇杆滚上屏、占位秒表在等首字节时也跟着顺了。
 *   · 修：等首字节时按 B 叫停，原来会被当成失败、退回非流式反手再发一条
 *     （还要等满 60 秒）—— 现在按叫停收尾（与流里叫停同一条路）。
 *
 * 0.99.13（2026-12-18）：
 *   · 修（真机 400 的根）：build_request 在"历史收在 assistant"那条支路
 *     多写了一个收尾引号（`…动作。""}],"stream":true}`）→ 服务端每次都回
 *     「Failed to parse the request body as JSON: messages[N]: expected `,` or `}`」。
 *     234a2b1 把引号闭合改成延后统一做时漏删的一句；只有"上一轮失败过、
 *     历史末尾是 user"时走合并支路才侥幸正常，所以现象是"失败后重发能成、
 *     成功后下一句必 400"。tools/check_roles.py 已改成逐字节复刻并实测能抓。
 *   · 修（确认后回主页"卡顿好久"）：服务端已回 4xx 的失败不再退回非流式
 *     重发（body 一字未变，重发必再失败，真机实测白等 2.97 秒）。
 *   · 改：等首字节期间屏上不再是一个空 AI 气泡 —— 占位文案留着，并由请求
 *     心跳写成「正在思考… Ns」，秒数每秒走一格。
 *
 * 0.99.12（2026-12-18）：
 *   · 修（真机事故）：CIA 自带系统说明书（CFA content）会让主菜单
 *     在按「说明书」时 data abort（menu 进程 0004003000009802）→ 开机几秒崩。
 *     这次重新打包**不挂说明书**（build.py 默认就不挂，要 AIC_MANUAL=1）。
 *     软件内那份说明书还在，不受影响。
 *   · 修：包在 FBI/主菜单里一直自称「测试版 0.99.5」—— 描述文字写死在
 *     build.py，改成从 APP_VERSION_NAME 现读（0.99.6~0.99.11 全部中招）
 * 0.99.5（2026-10-23）—— **首个公开测试版**：
 *   · 改名 3DS AI Agent Tool；署名 acrac 设计 / DeepSeek V4.1-Flash 制作
 *   · 修：设置屏 23 行只能逐行按方向键（加 L/R 整屏翻页）
 *   · 修：主页 B 键掉进 M1 验收页（调试入口泄漏）
 *   · 修：主页 SELECT 阻塞式网络自检（搬进设置屏诊断分类）
 *   · 修：每帧写 SD 卡导致 6.8fps（帧率提升到 15.7fps @模拟器）
 *   · 修：主页/「更多」/对话屏页脚与实际行为不符，补 [ZL] 说话提示 */
#define APP_VERSION_CODE 135
#define APP_VERSION_NAME "0.99.36"

#define OTA_MAX_ARTIFACTS 4

/* 更新源。**编译期常量，故意不进 config.json**（G1）：
 * 让 SD 卡上的文件决定从哪下载，等于把更新源的管辖权交出去。 */
extern const char kUpdateBase[];

/* 更新源候选表（只读，给验收探针和诊断用）。
 * 2026-10-24 起是**一串**：自定义域名 + bucket 规范域名，
 * 前者证书名对不上时自动落到后者。见 ota.c 顶部说明。 */
int         ota_base_count(void);
const char *ota_base_url(int i);      /* i 越界返回 NULL */
const char *ota_last_base(void);      /* 上次成功的那个 */


typedef struct {
    char kind[12];      /* 3dsx / cia */
    char file[32];
    int  size;
    char sha256[65];
    char install[12];   /* replace = 直接覆盖；fbi = 只能写到卡上让用户装 */
} OtaArtifact;

typedef struct {
    int  schema;
    int  version_code;
    char version_name[24];
    char channel[12];
    int  min_supported;
    char notes[192];
    int  count;
    OtaArtifact art[OTA_MAX_ARTIFACTS];
} OtaManifest;

typedef enum {
    OTA_NONE = 0,
    OTA_NO_PACKAGE,      /* 卡上没有更新包 */
    OTA_UP_TO_DATE,      /* 包里的版本不比当前新 */
    OTA_AVAILABLE,       /* 有可用更新，还没校验产物 */
    OTA_VERIFY_OK,       /* 摘要都对得上，可以装 */
    OTA_DONE,            /* 已安装（或已放到该放的位置） */
    OTA_ERR_PARSE,       /* manifest 读不出来 */
    OTA_ERR_TOO_OLD,     /* 降级包 —— 拒绝，这是安全信号不是报错 */
    OTA_ERR_MISMATCH,    /* 大小或摘要不符 */
    OTA_ERR_IO,          /* 读写失败 */
    OTA_ERR_NET,         /* 连不上更新源（网络/TLS/DNS/非 200）—— 与"包坏了"完全两件事 */
} OtaState;

const char *ota_state_text(OtaState s);

/* ---- 在线检查与下载（L2）----
 *
 * ★ 与离线通道的**分工**，别混：
 *   ota_scan_local  管"卡上已经有的包"（读 manifest + 校验产物）
 *   ota_fetch_remote 只读**几百字节的 manifest**，拿到"线上是什么版本"
 *   ota_download    把某个产物拉到 update/ 下的 .partial，校验后 rename
 *
 * 为什么检查与下载分成两个函数：检查便宜（几百字节）、下载贵（几 MB），
 * 而且两者的失败原因完全不同（连不上 vs 摘要不符）。合成一个的话
 * 失败提示只能写"更新失败"，等于没提示。
 *
 * ⚠️ 在线检查**只能到 OTA_AVAILABLE**，永远到不了 OTA_VERIFY_OK ——
 *    因为此时包里根本没有产物可校验。必须先 ota_download，
 *    再 ota_scan_local 把状态推到 VERIFY_OK，才允许安装。
 */
bool ota_fetch_remote(const char *channel, OtaManifest *m, OtaState *state,
                      char *detail, size_t cap);

/* 上一次 ota_fetch_remote 读到的**原始 manifest 文本**（不下发所有权，别 free）。
 *
 * 为什么需要它：下载完必须把这份文本也落到 update/manifest.json。
 * 不落的话 ota_scan_local 会拿**卡上旧的那份**去核对新下载的产物 ——
 * 大小/摘要必然对不上，用户看到的是"包坏了"，其实是我们没同步 manifest。
 * 2026-10-17 实测就是这么红的。 */
const char *ota_remote_raw(size_t *n);

/* 下载进度回调（可选）。
 *
 * pct  = 0..100（按 manifest 声明的 size 算，不是按已收字节和总数猜）
 * file = 正在下的产物名
 *
 * 为什么要有它：下载是一个**阻塞调用**，中间不会回到主循环 ——
 * 上层轮询不到进度，只有真正在收数据的那一层（file_sink）知道走到哪了。
 * 回调里可以重绘界面（同一线程，没有并发问题）。 */
typedef void (*OtaProgressCb)(int pct, const char *file);
void ota_set_progress_cb(OtaProgressCb cb);

/* 下载第 idx 个产物到 OTA_DIR。边下边算 sha256，只有校验通过才 rename 成
 * 正式文件名 —— 中途断网/断电只会留下一个 .partial，绝不会留半个"正式包"
 * 让下一次检查把它当成可安装的东西。 */
bool ota_download(const char *channel, const OtaManifest *m, int idx,
                  char *err, size_t errsz);


/* 更新包放在哪 */
const char *ota_dir(void);

/* 清单路径（跟着 ota_dir() 走）。下载/校验/安装都用它，别自己拼。 */
const char *ota_manifest_path(void);

/* 解析 manifest 文本。结构不对就返回 false。 */
bool ota_parse(const char *json, size_t n, OtaManifest *m);

/* 与当前版本比较：1 = 有更新，0 = 一样，-1 = 更旧（必须拒绝） */
int ota_compare(const OtaManifest *m, int cur_code);

/* 扫卡上的更新包：读 manifest -> 比版本 -> 逐个验 size 和 sha256。
 * detail 会填一句人话（哪一步、哪个文件出问题），直接给 UI 显示。 */
bool ota_scan_local(OtaManifest *m, OtaState *state, char *detail, size_t cap);

/* ★ 轻量版：同上，但**跳过 sha256**（只验存在性 + size）。
 *
 * 为什么要有它（2026-10-18「选更新卡顿」优化）：
 *   ota_scan_local 对每个产物跑 sha256_file() 全文件读一遍 ——
 *   3dsx ~5MB + cia ~4MB 就是 9MB 同步读 + 哈希，ARM11 上好几秒，
 *   而 update_enter() 是在**进屏时同步调用**的，期间主循环完全冻结。
 *   轻量版只做 O(1) 的元数据操作（fopen/ftell + manifest 解析），
 *   进屏能立刻出画面；真正的 sha256 闸门留到 do_install() 之前，
 *   用户点了「允许」才付那份代价。
 *
 * 【安全语义不变】返回 OTA_VERIFY_OK 的仍然是 ota_scan_local（完整校验）。
 *   轻量版最多推到 OTA_AVAILABLE —— 它就代表"看着像有更新，还没校验"，
 *   这是枚举里本来就有的状态，不是新造的宽松态。 */
bool ota_scan_local_fast(OtaManifest *m, OtaState *state,
                         char *detail, size_t cap);

/* 装第 idx 个产物。3dsx 直接覆盖；cia 只复制到 cias/ 并如实告诉用户
 * 「下一步得你自己去 FBI 里点一下」—— 装 CIA 走 AM 服务，自制程序没那权限。 */
bool ota_install(const OtaManifest *m, int idx, char *err, size_t errsz);
