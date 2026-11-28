/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stddef.h>

#include "fb.h"
#include "homebrew.h"
#include "kapi.h"
#include "pad.h"
#include "sched.h"
#include "video.h"

static uint32_t next_pad_probe;
static bool pad_ready;
static uint32_t *boot_pixels;
static uint32_t *scanout_pixels;

static void present(void)
{
    uint32_t *completed = g_fb.pixels;
    fb_flush();
    video_set_scanout((uint32_t)(uintptr_t)completed);
    g_fb.pixels = scanout_pixels;
    scanout_pixels = completed;
}

static uint32_t read_buttons(void)
{
    uint32_t now = kapi_ticks_ms();
    struct pad_state state = {0};

    if (!pad_ready && (int32_t)(now - next_pad_probe) >= 0) {
        pad_ready = pad_init() == 0;
        next_pad_probe = kapi_ticks_ms() + 1000u;
    }
    if (pad_ready && pad_poll(&state) && state.connected) {
        return COPPERMINE_PAD_CONNECTED | state.buttons;
    }
    if (pad_ready && !state.connected) {
        pad_ready = false;
        next_pad_probe = kapi_ticks_ms() + 1000u;
    }
    return 0;
}

const struct coppermine_homebrew_api *homebrew_get_api(void)
{
    static struct coppermine_homebrew_api api = {
        .version = COPPERMINE_API_VERSION,
        .fill_rect = fb_fill_rect,
        .draw_string = fb_draw_string,
        .present = present,
        .ticks_ms = kapi_ticks_ms,
        .sleep_ms = kapi_delay_ms,
        .buttons = read_buttons,
    };

    uint32_t frame_bytes = (g_fb.pitch * g_fb.height + 63u) & ~63u;
    if (!g_fb.pixels || frame_bytes > (VIDEO_FRAMEBUFFER_RESERVE_MIB << 19)) {
        return NULL;
    }
    if (!fb_title_active()) {
        api.width = g_fb.width;
        api.height = g_fb.height;
        next_pad_probe = kapi_ticks_ms();
        fb_set_title_active(true);
        boot_pixels = scanout_pixels = g_fb.pixels;
        g_fb.pixels += frame_bytes / sizeof(*g_fb.pixels);
    }
    return &api;
}

void homebrew_finish(void)
{
    if (fb_title_active()) {
        sched_preempt_disable();
        g_fb.pixels = boot_pixels;
        fb_set_title_active(false);
        boot_screen_restore();
        video_set_scanout((uint32_t)(uintptr_t)boot_pixels);
        sched_preempt_enable();
    }
}
