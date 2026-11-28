/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_PAD_H
#define FW_PAD_H

#include <stdbool.h>
#include <stdint.h>

#define PAD_DPAD_UP    0x0001
#define PAD_DPAD_DOWN  0x0002
#define PAD_DPAD_LEFT  0x0004
#define PAD_DPAD_RIGHT 0x0008
#define PAD_START      0x0010
#define PAD_BACK       0x0020
#define PAD_LSTICK     0x0040
#define PAD_RSTICK     0x0080
#define PAD_A          0x0100
#define PAD_B          0x0200
#define PAD_X          0x0400
#define PAD_Y          0x0800
#define PAD_BLACK      0x1000
#define PAD_WHITE      0x2000
#define PAD_LTRIGGER   0x4000
#define PAD_RTRIGGER   0x8000

struct pad_state {
    bool connected;
    uint16_t buttons;
    int16_t left_x, left_y;
};

/* Call from one task after PCI enumeration and timer initialization.
 * Returns 0 if a controller was found. Retry after a failed poll. */
int pad_init(void);
void pad_shutdown(void);

/* Read one snapshot. Returns false and clears the state on disconnect. */
bool pad_poll(struct pad_state *state);

#endif
