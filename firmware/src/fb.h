/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_FB_H
#define FW_FB_H

#include <stdint.h>

/* 32-bit pixels, 0x00RRGGBB. */
#define RGB(r, g, b) (((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (b))

struct framebuffer {
    uint32_t *pixels;
    uint32_t width, height;
    uint32_t pitch;         /* bytes per row */
};

extern struct framebuffer g_fb;

void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  uint32_t color);
void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg);
void fb_draw_string(uint32_t x, uint32_t y, const char *s, uint32_t fg,
                    uint32_t bg);

/* Text console in a rectangle of the framebuffer. Output from kprintf is
 * mirrored here once fbcon_enable() has been called. */
void fbcon_enable(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  uint32_t fg, uint32_t bg);
void fbcon_putc(char c);

/* Make sure everything drawn is visible to the GPU. */
void fb_flush(void);

/* While a title owns the framebuffer, firmware text and uptime stay off it. */
void fb_set_title_active(int active);
int fb_title_active(void);

#endif
