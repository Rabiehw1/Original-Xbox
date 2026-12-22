/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Requests that Coppermine's own firmware makes of the emulator through
 * the host options port (hw/xbox/xbox.c, firmware/src/host-options.h).
 */
#ifndef HW_XBOX_COPPERMINE_HOST_H
#define HW_XBOX_COPPERMINE_HOST_H

#include <stdbool.h>

/* Host options port diagnostic, paired with firmware/src/host-options.h. */
#define COPPERMINE_DISC_CHECK_FAILED 9

/*
 * True once after the running game asked for the Xbox dashboard, which
 * Coppermine doesn't have; the machine is paused by then. reason is the
 * dashboard page it asked for (LaunchData's first word, 0x7f: other).
 */
bool coppermine_host_take_dashboard_request(unsigned *reason, unsigned *detail);

#endif
