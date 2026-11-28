/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_HOMEBREW_API_H
#define FW_HOMEBREW_API_H

#include <stdint.h>

/* Private CopperMine test ABI, exposed through XBE ordinal 0x7f00. */
#define COPPERMINE_API_VERSION      1u
#define COPPERMINE_API_THUNK_ADDR   0x01010000u
#define COPPERMINE_BUTTON_START     0x0010u
#define COPPERMINE_BUTTON_BACK      0x0020u
#define COPPERMINE_BUTTON_A         0x0100u
#define COPPERMINE_BUTTON_B         0x0200u
#define COPPERMINE_PAD_CONNECTED    0x80000000u

struct coppermine_homebrew_api {
    uint32_t version;
    uint32_t width, height;
    void (*fill_rect)(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      uint32_t color);
    void (*draw_string)(uint32_t x, uint32_t y, const char *text,
                        uint32_t fg, uint32_t bg);
    void (*present)(void);
    uint32_t (*ticks_ms)(void);
    void (*sleep_ms)(uint32_t ms);
    uint32_t (*buttons)(void);
};

#endif
