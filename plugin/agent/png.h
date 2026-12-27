/*
 * png.h —— RGB888 截图 → PNG（写进调用方给的缓冲，不依赖 malloc）
 *
 * 和翻译插件那份的区别：输入是 **RGB**（lcd_grab 的输出就是 RGB888），
 * 而且输出写进静态缓冲 —— 插件里堆很紧，少一次 300KB 的 malloc 就少一处
 * 失败模式；也不会有"内存不够"这种说不清的错。
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* rgb: w*h*3 字节，顺序 R,G,B。out/cap: 输出缓冲。
 * 成功返回 PNG 字节数（>0），失败返回 0。 */
size_t png_encode_rgb(const uint8_t *rgb, int w, int h,
                      uint8_t *out, size_t cap);
