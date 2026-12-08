/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_FONT_H
#define FW_FONT_H

#include <stdint.h>

#define FONT_WIDTH  8
#define FONT_HEIGHT 16
#define FONT_FIRST  0x20
#define FONT_LAST   0x7E

/* One byte per row, most significant bit = leftmost pixel. */
extern const uint8_t font_glyphs[FONT_LAST - FONT_FIRST + 1][FONT_HEIGHT];

#endif
