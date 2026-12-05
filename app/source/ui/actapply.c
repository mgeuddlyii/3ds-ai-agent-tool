/*
 * actapply.c -- 见 actapply.h
 */

#include "actapply.h"

#include "app.h"
#include "config.h"
#include "widgets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "uistr.h"

bool act_apply_setting(const char *key, const char *value,
                       char *msg, size_t cap)
{
    AppConfig *c = app_cfg();
    bool  b;
    long  n;

    if (!key || !value || !msg || cap == 0)
        return false;
    msg[0] = '\0';

    b = (strcmp(value, "on") == 0);
    n = strtol(value, NULL, 10);

    if (!strcmp(key, "theme")) {
        snprintf(c->ui.theme, sizeof c->ui.theme, "%s", value);
        w_theme(strcmp(value, "dark") ? W_THEME_LIGHT : W_THEME_DARK);
    } else if (!strcmp(key, "fontsize")) {
        snprintf(c->ui.font_size, sizeof c->ui.font_size, "%s", value);
    } else if (!strcmp(key, "depth")) {
        c->ui.depth = (float)n / 100.0f;
    } else if (!strcmp(key, "level")) {
        /* ⚠️ 这里必须先剥掉 'L'。
         *
         * value 已经被 shared/actions.c 规范化成 "L0".."L3"，
         * 而 strtol 遇到第一个非数字就停 —— strtol("L1") 返回的是 **0**，
         * 不是 1。于是"把安全等级提到 L1"会静默地把它写成 L0：
         * 落盘返回 true、确认屏显示"已执行"、而配置一点没变。
         *
         * 这个 bug 是 actprobe 抓出来的：它读回了 current_level，
         * 才看见"写进去 L1、读回来 L0"。只看返回值的话一路绿。
         */
        const char *p = value;
        int want;

        if (*p == 'L' || *p == 'l')
            ++p;
        want = (int)strtol(p, NULL, 10);

        /* ★★ 2026-12-05：**不允许 AI 把等级提到 L4/L5**（B-27）。
         *
         *   设置屏对"提高且 > L3"要求 konami_unlocked()，注释写明这是为了
         *   切断"AI 建议提权"这条链；而这条路（AI 发 `sec.level` 动作）
         *   原来是直接写字段，没有任何密码检查 —— 一道确认屏就能从 L1 到 L5，
         *   等于 L5 的"任意读写"可以由模型自己申请。那道密码门形同虚设。
         *
         *   现在的口径：
         *     · 降级（want <= 当前）—— 随时可以。降级只会让权限变小。
         *     · 升到 L0..L3  —— 可以（这仍在"沙箱内"的范围里）。
         *     · 升到 L4/L5  —— **拒绝**，让用户自己去设置屏开（那里有密码门）。
         *   理由：L4/L5 是"能写卡上任意位置"，这个决定必须由人主动做出，
         *   不能是"AI 建议 + 一次确认"的结果。用户想要，自己开一次就够了。
         *
         *   ⚠️ 不要用"多次确认"来替代这条：确认屏的文案是模型写的回复，
         *   用户看到的是它教的话。让一个正在申请提权的模型来写提权说明，
         *   怎么确认都不算数。 */
        if (want > SEC_LEVEL_LOWLEVEL && want > c->security.current_level) {
            snprintf(msg, cap,
                     "AI 不能把安全等级提到 L4/L5（那等于任意读写卡上文件）。"
                     "要开请在「设置 → 安全等级」里手动调 —— 那里有密码门。");
            return false;
        }

        c->security.current_level = want;
        /* 记住选择：否则下次启动又掉回 L0，用户会以为没生效。
         * 这一位是"AI 自己改了自己的权限范围"——所以它**必须**被记住，
         * 否则用户批准了一个不会生效的改动，那比不批准更糟。 */
        c->security.persist_level  = true;
    } else if (!strcmp(key, "guard.confirm_delete")) {
        c->guard.confirm_delete = b;
    } else if (!strcmp(key, "guard.confirm_bulk")) {
        c->guard.confirm_bulk = b;
    } else if (!strcmp(key, "guard.max_write_kb")) {
        c->guard.max_write_kb = (int)n;
    } else if (!strcmp(key, "guard.max_batch_files")) {
        c->guard.max_batch_files = (int)n;
    } else if (!strcmp(key, "nand_backup.remind_on_startup")) {
        c->nand_backup.remind_on_startup = b;
    } else if (!strcmp(key, "ota.enabled")) {
        c->ota.enabled = b;
    } else if (!strcmp(key, "ota.auto_check")) {
        c->ota.auto_check = b;
    } else if (!strcmp(key, "diag.show_layout_overflow")) {
        c->diag.show_layout_overflow = b;
    } else if (!strcmp(key, "diag.show_notes")) {
        c->diag.show_notes = b;
    } else if (!strcmp(key, "diag.verbose_status")) {
        c->diag.verbose_status = b;
    } else {
        /* 走到这里说明 shared 的白名单与这里的映射不一致 —— 那是代码漏改，
         * 不是用户的输入有问题。措辞要分开，否则用户会去改自己的说法。 */
        snprintf(msg, cap, "%s", S(S0001));
        return false;
    }

    if (!app_cfg_save_now()) {
        snprintf(msg, cap, S(S0002));
        return false;
    }

    snprintf(msg, cap, S(S0003), key, value);
    return true;
}
