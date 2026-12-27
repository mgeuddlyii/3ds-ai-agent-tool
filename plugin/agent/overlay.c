/*
 * overlay.c -- 见 overlay.h
 *
 * 绘制缓冲布局：RGB888 row-major，宽 OV_W=320、高 OV_H=240（230400 字节，bss）。
 */

#include "overlay.h"
#include "font16.h"
#include "lcd.h"

#include <string.h>

static uint8_t g_comp[(size_t)OV_W * OV_H * 3];
static LcdFb   g_lfb;

const unsigned char *font16_find(uint32_t cp)
{
    int lo = 0, hi = g_font16_count - 1;

    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_font16_index[mid].cp == cp)
            return g_font16_bits + (size_t)g_font16_index[mid].idx * 32;
        if (g_font16_index[mid].cp < cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return NULL;
}

static inline void px(int x, int y, uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t *p;

    if (x < 0 || y < 0 || x >= OV_W || y >= OV_H)
        return;
    p = g_comp + ((size_t)y * OV_W + (size_t)x) * 3;
    p[0] = r;
    p[1] = g;
    p[2] = b;
}

bool ov_begin(void)
{
    return lcd_visible(1, &g_lfb) == 0;
}

void ov_end(void)
{
    lcd_blit(&g_lfb, 0, 0, OV_W, OV_H, g_comp, OV_W * 3);
}

void ov_fill(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + w; ++xx)
            px(xx, yy, r, g, b);
}

void ov_frame(int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
    for (int i = 0; i < w; ++i) {
        px(x + i, y, r, g, b);
        px(x + i, y + h - 1, r, g, b);
    }
    for (int i = 0; i < h; ++i) {
        px(x, y + i, r, g, b);
        px(x + w - 1, y + i, r, g, b);
    }
}

static uint32_t utf8_next(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t cp;
    int      n;

    if (p[0] < 0x80)              { cp = p[0];         n = 1; }
    else if ((p[0] & 0xE0) == 0xC0) { cp = p[0] & 0x1F; n = 2; }
    else if ((p[0] & 0xF0) == 0xE0) { cp = p[0] & 0x0F; n = 3; }
    else if ((p[0] & 0xF8) == 0xF0) { cp = p[0] & 0x07; n = 4; }
    else { *s += 1; return 0xFFFD; }

    for (int i = 1; i < n; ++i) {
        if ((p[i] & 0xC0) != 0x80) { *s += 1; return 0xFFFD; }
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    *s += n;
    return cp;
}

int ov_text(int x, int y, int max_x, const char *s, uint8_t r, uint8_t g, uint8_t b)
{
    if (!s)
        return x;

    while (*s && x + 16 <= max_x) {
        uint32_t cp = utf8_next(&s);
        const unsigned char *gl = font16_find(cp);

        if (!gl) {
            /* 缺字画方框：看得见"少了字" */
            ov_frame(x + 3, y + 3, 10, 10, r, g, b);
        } else {
            for (int ry = 0; ry < 16; ++ry) {
                int row = (gl[ry * 2] << 8) | gl[ry * 2 + 1];

                for (int rx = 0; rx < 16; ++rx)
                    if (row & (1 << (15 - rx)))
                        px(x + rx, y + ry, r, g, b);
            }
        }
        x += 16;
    }
    return x;
}

void ov_mirror(int x, int y, int w, int h, const uint8_t *rgb, int sw, int sh)
{
    if (!rgb || sw <= 0 || sh <= 0 || w <= 0 || h <= 0)
        return;

    for (int dy = 0; dy < h; ++dy) {
        int sy = (int)((long long)dy * sh / h);
        const uint8_t *row = rgb + (size_t)sy * (size_t)sw * 3;

        for (int dx = 0; dx < w; ++dx) {
            int sx = (int)((long long)dx * sw / w);
            const uint8_t *p = row + (size_t)sx * 3;

            px(x + dx, y + dy, p[0], p[1], p[2]);
        }
    }
}
