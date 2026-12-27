/*
 * png.c —— 见 png.h
 *
 * 只用 zlib：IHDR / IDAT / IEND 三块。输入 RGB888，直接按 PNG 的 RGB 顺序
 * 写（不再像翻译插件那份那样把 RGB 当 BGR 再交换）。
 */

#include "png.h"

#include <string.h>
#include <zlib.h>

/* 最大一帧：上屏 400x240x3 + 每行 1 字节 filter */
#define PNG_RAW_MAX (400 * 240 * 3 + 240)
static uint8_t s_raw[PNG_RAW_MAX];

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

size_t png_encode_rgb(const uint8_t *rgb, int w, int h,
                      uint8_t *out, size_t cap)
{
    size_t  raw_n, pos;
    uLongf  dlen;
    uLong   crc;

    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };

    if (!rgb || !out || w <= 0 || h <= 0)
        return 0;

    raw_n = (size_t)w * h * 3 + (size_t)h;
    if (raw_n > sizeof s_raw)
        return 0;

    for (int y = 0; y < h; ++y) {
        uint8_t *row = s_raw + (size_t)y * ((size_t)w * 3 + 1);

        row[0] = 0;                         /* filter: None */
        memcpy(row + 1, rgb + (size_t)y * w * 3, (size_t)w * 3);
    }

    /* 8(sig) + 25(IHDR) + 12(IDAT 头) + 12(IEND) = 57 字节固定开销 */
    if (cap < 57 + 64)
        return 0;

    memcpy(out, sig, 8);

    /* IHDR：8..32 */
    put32(out + 8, 13);
    memcpy(out + 12, "IHDR", 4);
    put32(out + 16, (uint32_t)w);
    put32(out + 20, (uint32_t)h);
    out[24] = 8;        /* bit depth */
    out[25] = 2;        /* color type: RGB */
    out[26] = 0;        /* compression */
    out[27] = 0;        /* filter */
    out[28] = 0;        /* interlace */
    crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out + 12, 17);
    put32(out + 29, (uint32_t)crc);

    /* IDAT：33.. ；压缩数据从 41 开始 */
    dlen = (uLongf)(cap - 57);
    if (compress2(out + 41, &dlen, s_raw, (uLong)raw_n, 6) != Z_OK)
        return 0;
    put32(out + 33, (uint32_t)dlen);
    memcpy(out + 37, "IDAT", 4);
    crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out + 37, (uInt)(4 + dlen));
    put32(out + 41 + dlen, (uint32_t)crc);

    pos = 41 + (size_t)dlen + 4;

    /* IEND */
    put32(out + pos, 0);
    memcpy(out + pos + 4, "IEND", 4);
    put32(out + pos + 8, 0xAE426082u);

    return pos + 12;
}
