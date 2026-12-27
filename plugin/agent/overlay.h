/*
 * overlay.h -- 插件自绘整屏浮层（下屏 320x240）的合成缓冲 + 文字
 *
 * 做法与翻译插件 hud 相同：先在 RAM 里画一整屏 RGB888（g_comp），
 * 再一次性 lcd_blit 贴到 LCD 真帧缓冲 —— 不走 gsp/gfx（插件里会死锁），
 * 也不逐像素直写寄存器（那块慢）。
 *
 * 字库复用 translate/font16.c（ASCII + GB2312 16x16 点阵）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define OV_W 320
#define OV_H 240

/* 取当前可见的下屏帧缓冲。返回 false = 拿不到（别画）。 */
bool ov_begin(void);

/* 把合成缓冲整屏贴回 LCD 可见帧缓冲。 */
void ov_end(void);

void ov_fill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b);
void ov_frame(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b);

/* 画一行字（UTF-8，16px），到 max_x 就停。返回画完后的 x。 */
int  ov_text(int x, int y, int max_x, const char *s, uint8_t r, uint8_t g, uint8_t b);

/* 把 src（sw x sh RGB888）最近邻缩放进 (x,y,w,h) 的框里（上屏镜像用）。 */
void ov_mirror(int x, int y, int w, int h, const uint8_t *rgb, int sw, int sh);
