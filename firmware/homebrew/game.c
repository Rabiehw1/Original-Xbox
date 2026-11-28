/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdbool.h>
#include <stdint.h>

#include "homebrew-api.h"

/* Flux Rail uses two tracks and one action. All artwork is drawn from
 * rectangles and the runtime's text font. Positions use 1/1000 pixels. */
enum {
    SCREEN_WIDTH = 640,
    SCREEN_HEIGHT = 480,
    TRACK_TOP = 70,
    TRACK_BOTTOM = 428,
    TRACK_SPACING = 152,
    CART_Y = 353,
    CART_HEIGHT = 40,
    GATE_HEIGHT = 25,
    TIE_STEP = 36,
    PX = 1000,
    MAX_SCORE = 999999,
    FRAME_MS = 16,
    MAX_STEP_MS = 65,
};

enum {
    SKY = 0x101C2C,
    HUD = 0x111A27,
    INK = 0x09202A,
    TRACK = 0x192A3B,
    TIE = 0x2C4354,
    RAIL = 0x7094A0,
    EDGE = 0x304B5C,
    FOAM = 0xB9EAE6,
    MINT = 0x5DE8BA,
    SUN = 0xFFC55D,
    RED = 0xFF785E,
    LIGHT = 0xF6F2DD,
    PANEL = 0x18283A,
};

enum phase {
    INTRO,
    RUNNING,
    CRASHED,
};

struct game {
    enum phase phase;
    uint32_t track;
    uint32_t gate_track;
    uint32_t gate_repeat;
    uint32_t gate_y;
    uint32_t tie_scroll;
    uint32_t score;
    uint32_t best;
    uint32_t random;
};

static uint32_t track_center(uint32_t track)
{
    return (SCREEN_WIDTH - TRACK_SPACING) / 2 + track * TRACK_SPACING;
}

static uint32_t text_width(const char *text)
{
    uint32_t width = 0;
    while (*text++) {
        width += 8;
    }
    return width;
}

static void center_text(const struct coppermine_homebrew_api *api,
                        uint32_t y, const char *text, uint32_t fg, uint32_t bg)
{
    api->draw_string((SCREEN_WIDTH - text_width(text)) / 2, y, text, fg, bg);
}

static void score_text(char result[7], uint32_t score)
{
    result[6] = '\0';
    for (uint32_t i = 6; i != 0; --i) {
        result[i - 1] = (char)('0' + score % 10);
        score /= 10;
    }
}

static void draw_logo(const struct coppermine_homebrew_api *api, uint32_t y)
{
    /* Original 5x7 lettering for FLUX RAIL. */
    static const uint8_t letters[][7] = {
        {31, 16, 16, 30, 16, 16, 16},  /* F */
        {16, 16, 16, 16, 16, 16, 31},  /* L */
        {17, 17, 17, 17, 17, 17, 14},  /* U */
        {17, 17, 10, 4, 10, 17, 17},   /* X */
        {0, 0, 0, 0, 0, 0, 0},       /* space */
        {30, 17, 17, 30, 20, 18, 17},  /* R */
        {14, 17, 17, 31, 17, 17, 17},  /* A */
        {31, 4, 4, 4, 4, 4, 31},      /* I */
        {16, 16, 16, 16, 16, 16, 31},  /* L */
    };
    enum {
        SCALE = 5,
        PITCH = 6 * SCALE,
        LETTER_COUNT = sizeof(letters) / sizeof(letters[0]),
    };
    uint32_t left = (SCREEN_WIDTH - (LETTER_COUNT * PITCH - SCALE)) / 2;
    for (uint32_t i = 0; i < LETTER_COUNT; ++i) {
        for (uint32_t row = 0; row < 7; ++row) {
            for (uint32_t col = 0; col < 5; ++col) {
                if (letters[i][row] & (16u >> col)) {
                    api->fill_rect(left + i * PITCH + col * SCALE,
                                   y + row * SCALE, SCALE, SCALE,
                                   i < 4 ? LIGHT : MINT);
                }
            }
        }
    }
}

static void draw_track(const struct coppermine_homebrew_api *api,
                       const struct game *game, uint32_t center)
{
    api->fill_rect(center - 55, TRACK_TOP, 110, TRACK_BOTTOM - TRACK_TOP, TRACK);
    for (uint32_t y = TRACK_TOP + game->tie_scroll / PX;
         y + 4 < TRACK_BOTTOM; y += TIE_STEP) {
        api->fill_rect(center - 49, y, 98, 4, TIE);
    }
    api->fill_rect(center - 34, TRACK_TOP, 3, TRACK_BOTTOM - TRACK_TOP, RAIL);
    api->fill_rect(center + 31, TRACK_TOP, 3, TRACK_BOTTOM - TRACK_TOP, RAIL);
}

static void draw_gate(const struct coppermine_homebrew_api *api,
                      uint32_t center, uint32_t y)
{
    api->fill_rect(center - 42, y + 3, 84, GATE_HEIGHT, INK);
    api->fill_rect(center - 40, y, 80, GATE_HEIGHT - 2, SUN);
    api->fill_rect(center - 36, y + 5, 72, 10, INK);
    for (uint32_t i = 0; i < 6; ++i) {
        api->fill_rect(center - 34 + i * 12, y + 6, 4, 8, SUN);
    }
    api->fill_rect(center - 36, y + 19, 72, 4, RED);
}

static void draw_cart(const struct coppermine_homebrew_api *api,
                      const struct game *game)
{
    uint32_t x = track_center(game->track);
    uint32_t body = game->phase == CRASHED ? RED : MINT;

    api->fill_rect(x - 23, CART_Y + 8, 46, CART_HEIGHT - 12, INK);
    api->fill_rect(x - 18, CART_Y + 5, 36, CART_HEIGHT - 5, body);
    api->fill_rect(x - 12, CART_Y, 24, 8, body);
    api->fill_rect(x - 12, CART_Y + 10, 24, 10, INK);
    api->fill_rect(x - 9, CART_Y + 11, 18, 3, FOAM);
    api->fill_rect(x - 12, CART_Y + 32, 4, 5, LIGHT);
    api->fill_rect(x + 8, CART_Y + 32, 4, 5, LIGHT);
}

static void draw_hud(const struct coppermine_homebrew_api *api,
                     const struct game *game)
{
    char score[7];
    api->fill_rect(0, 0, SCREEN_WIDTH, TRACK_TOP, HUD);
    api->fill_rect(0, TRACK_TOP - 2, SCREEN_WIDTH, 2, EDGE);
    api->draw_string(28, 25, "SCORE", RAIL, HUD);
    score_text(score, game->score);
    api->draw_string(28, 45, score, LIGHT, HUD);
    api->draw_string(564, 25, "BEST", RAIL, HUD);
    score_text(score, game->best);
    api->draw_string(564, 45, score, SUN, HUD);
    if (game->phase != INTRO) {
        center_text(api, 27, "F L U X   R A I L", MINT, HUD);
    }

    api->fill_rect(0, TRACK_BOTTOM, SCREEN_WIDTH, SCREEN_HEIGHT - TRACK_BOTTOM, HUD);
    api->fill_rect(0, TRACK_BOTTOM, SCREEN_WIDTH, 2, EDGE);
    center_text(api, 447, "A  CHANGE TRACK       B  EXIT", FOAM, HUD);
}

static void draw_panel(const struct coppermine_homebrew_api *api,
                       const struct game *game, bool connected)
{
    if (game->phase == RUNNING && connected) {
        return;
    }
    uint32_t accent = game->phase == CRASHED ? RED : MINT;
    api->fill_rect(101, 139, 444, 204, INK);
    api->fill_rect(98, 131, 444, 204, PANEL);
    api->fill_rect(98, 131, 444, 3, accent);
    if (game->phase == INTRO) {
        draw_logo(api, 154);
        center_text(api, 211, "Switch tracks to clear the gates.", LIGHT, PANEL);
    } else if (game->phase == CRASHED) {
        center_text(api, 184, "GATE STRIKE", RED, PANEL);
    } else {
        center_text(api, 176, "PAUSED", MINT, PANEL);
        center_text(api, 211, "Your run will resume when you reconnect.", LIGHT, PANEL);
    }

    api->fill_rect(206, 254, 228, 42, accent);
    if (!connected) {
        center_text(api, 267, "CONNECT A CONTROLLER", INK, accent);
    } else if (game->phase == CRASHED) {
        center_text(api, 267, "PRESS A TO RETRY", INK, accent);
    } else {
        center_text(api, 267, "PRESS A TO START", INK, accent);
    }
}

static void draw_game(const struct coppermine_homebrew_api *api,
                      const struct game *game, bool connected)
{
    api->fill_rect(0, TRACK_TOP, SCREEN_WIDTH, TRACK_BOTTOM - TRACK_TOP, SKY);
    api->fill_rect(145, TRACK_TOP, 350, TRACK_BOTTOM - TRACK_TOP, EDGE);
    api->fill_rect(151, TRACK_TOP, 338, TRACK_BOTTOM - TRACK_TOP, INK);
    for (uint32_t side = 0; side < 2; ++side) {
        uint32_t stripe_x = 121 + side * 382;
        for (uint32_t y = TRACK_TOP + game->tie_scroll / PX;
             y + 12 < TRACK_BOTTOM; y += TIE_STEP) {
            api->fill_rect(stripe_x, y, 16, 3, EDGE);
            api->fill_rect(stripe_x + 4, y + 6, 8, 3, TIE);
        }
        draw_track(api, game, track_center(side));
    }
    if (game->phase != INTRO) {
        draw_gate(api, track_center(game->gate_track), game->gate_y / PX);
    }
    draw_cart(api, game);
    draw_hud(api, game);
    draw_panel(api, game, connected);
    api->present();
}

static void next_gate(struct game *game)
{
    game->random = game->random * 1664525u + 1013904223u;
    uint32_t track = game->random >> 31;
    if (track == game->gate_track && game->gate_repeat == 2) {
        track ^= 1;
    }
    game->gate_repeat = track == game->gate_track ? game->gate_repeat + 1 : 1;
    game->gate_track = track;
    game->gate_y = TRACK_TOP * PX;
}

static void start_run(struct game *game, uint32_t ticks)
{
    game->phase = RUNNING;
    game->score = 0;
    game->track = 0;
    game->gate_repeat = 0;
    game->tie_scroll = 0;
    game->random ^= ticks;
    next_gate(game);
}

static void update_run(struct game *game, bool switch_track, uint32_t elapsed)
{
    if (switch_track) {
        game->track ^= 1;
    }
    uint32_t level = game->score < 34 ? game->score : 34;
    uint32_t distance = (215 + 9 * level) * elapsed;
    game->tie_scroll = (game->tie_scroll + distance) % (TIE_STEP * PX);
    game->gate_y += distance;

    uint32_t y = game->gate_y / PX;
    if (game->track == game->gate_track &&
        y + GATE_HEIGHT > CART_Y + 4 && y < CART_Y + CART_HEIGHT - 4) {
        game->phase = CRASHED;
        return;
    }
    if (y >= CART_Y + CART_HEIGHT + 6) {
        if (game->score < MAX_SCORE) {
            ++game->score;
        }
        if (game->score > game->best) {
            game->best = game->score;
        }
        next_gate(game);
    }
}

uint32_t __attribute__((section(".text.entry"))) game_main(void)
{
    typedef const struct coppermine_homebrew_api *(*get_api_fn)(void);
    const volatile get_api_fn *slot =
        (const volatile get_api_fn *)(uintptr_t)COPPERMINE_API_THUNK_ADDR;
    get_api_fn get_api = *slot;
    const struct coppermine_homebrew_api *api = get_api ? get_api() : 0;
    if (!api || api->version != COPPERMINE_API_VERSION ||
        api->width != SCREEN_WIDTH || api->height != SCREEN_HEIGHT) {
        return 1;
    }

    struct game game = {.phase = INTRO, .random = 0x975E43A1u};
    uint32_t previous_buttons = api->buttons();
    uint32_t previous_ticks = api->ticks_ms();
    bool connected = (previous_buttons & COPPERMINE_PAD_CONNECTED) != 0;
    draw_game(api, &game, connected);

    for (;;) {
        uint32_t ticks = api->ticks_ms();
        uint32_t elapsed = ticks - previous_ticks;
        previous_ticks = ticks;
        if (elapsed > MAX_STEP_MS) {
            elapsed = MAX_STEP_MS;
        }

        uint32_t buttons = api->buttons();
        bool was_connected = connected;
        connected = (buttons & COPPERMINE_PAD_CONNECTED) != 0;
        uint32_t pressed = was_connected && connected ? buttons & ~previous_buttons : 0;
        previous_buttons = buttons;
        if (pressed & (COPPERMINE_BUTTON_B | COPPERMINE_BUTTON_BACK)) {
            return 0;
        }

        enum phase before = game.phase;
        if (connected) {
            if (before == RUNNING) {
                update_run(&game, (pressed & COPPERMINE_BUTTON_A) != 0, elapsed);
            } else if (pressed & (COPPERMINE_BUTTON_A | COPPERMINE_BUTTON_START)) {
                start_run(&game, ticks);
            }
        }
        if ((game.phase == RUNNING && connected) ||
            game.phase != before || connected != was_connected) {
            draw_game(api, &game, connected);
        }
        uint32_t frame_elapsed = api->ticks_ms() - ticks;
        api->sleep_ms(frame_elapsed < FRAME_MS ? FRAME_MS - frame_elapsed : 1);
    }
}
