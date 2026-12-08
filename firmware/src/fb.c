/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Linear framebuffer drawing and a scrolling text console. Original code.
 */
#include <stdint.h>

#include "cpu.h"
#include "fb.h"
#include "font.h"

struct framebuffer g_fb;
static int title_active;

void fb_set_title_active(int active)
{
    __atomic_store_n(&title_active, active, __ATOMIC_RELAXED);
}

int fb_title_active(void)
{
    return __atomic_load_n(&title_active, __ATOMIC_RELAXED);
}

static inline uint32_t *row(uint32_t y)
{
    return (uint32_t *)((uint8_t *)g_fb.pixels + y * g_fb.pitch);
}

void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  uint32_t color)
{
    if (!g_fb.pixels || x >= g_fb.width || y >= g_fb.height) {
        return;
    }
    if (w > g_fb.width - x) {
        w = g_fb.width - x;
    }
    if (h > g_fb.height - y) {
        h = g_fb.height - y;
    }
    for (uint32_t j = 0; j < h; j++) {
        uint32_t *p = row(y + j) + x;
        for (uint32_t i = 0; i < w; i++) {
            p[i] = color;
        }
    }
}

void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg)
{
    if (!g_fb.pixels || x >= g_fb.width || y >= g_fb.height ||
        FONT_WIDTH > g_fb.width - x || FONT_HEIGHT > g_fb.height - y) {
        return;
    }
    if (c < FONT_FIRST || c > FONT_LAST) {
        c = '?';
    }
    const uint8_t *glyph = font_glyphs[c - FONT_FIRST];
    for (uint32_t j = 0; j < FONT_HEIGHT; j++) {
        uint32_t *p = row(y + j) + x;
        uint8_t bits = glyph[j];
        for (uint32_t i = 0; i < FONT_WIDTH; i++) {
            p[i] = (bits & (0x80 >> i)) ? fg : bg;
        }
    }
}

void fb_draw_string(uint32_t x, uint32_t y, const char *s, uint32_t fg,
                    uint32_t bg)
{
    for (; *s && x < g_fb.width; s++, x += FONT_WIDTH) {
        fb_draw_char(x, y, *s, fg, bg);
    }
}

void fb_flush(void)
{
    /* The GPU reads RAM directly while our writes may sit in the CPU's
     * write-back cache. The Pentium III has no CLFLUSH, so flush it all. */
    wbinvd();
}

/* ---- text console -------------------------------------------------------- */

static struct {
    int enabled;
    uint32_t x, y, cols, rows;
    uint32_t col, line;
    uint32_t fg, bg;
} con;

void fbcon_enable(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  uint32_t fg, uint32_t bg)
{
    con.x = x;
    con.y = y;
    con.cols = w / FONT_WIDTH;
    con.rows = h / FONT_HEIGHT;
    con.col = con.line = 0;
    con.fg = fg;
    con.bg = bg;
    fb_fill_rect(x, y, con.cols * FONT_WIDTH, con.rows * FONT_HEIGHT, bg);
    con.enabled = g_fb.pixels && con.cols && con.rows;
}

static void fbcon_scroll(void)
{
    uint32_t line_px = FONT_HEIGHT;
    uint32_t width_px = con.cols * FONT_WIDTH;
    uint32_t last = con.y + (con.rows - 1) * line_px;

    for (uint32_t y = con.y; y < last; y++) {
        uint32_t *dst = row(y) + con.x;
        uint32_t *src = row(y + line_px) + con.x;
        for (uint32_t i = 0; i < width_px; i++) {
            dst[i] = src[i];
        }
    }
    fb_fill_rect(con.x, last, width_px, line_px, con.bg);
}

static void fbcon_newline(void)
{
    con.col = 0;
    if (con.line + 1 < con.rows) {
        con.line++;
    } else {
        fbcon_scroll();
    }
}

void fbcon_putc(char c)
{
    if (!con.enabled || fb_title_active()) {
        return;
    }
    if (c == '\r') {
        return;
    }
    if (c == '\n') {
        fbcon_newline();
        fb_flush();
        return;
    }
    if (con.col >= con.cols) {
        fbcon_newline();
    }
    fb_draw_char(con.x + con.col * FONT_WIDTH, con.y + con.line * FONT_HEIGHT,
                 c, con.fg, con.bg);
    con.col++;
}
