/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Coppermine's host options port (0xEA, see hw/xbox/xbox.c). The console
 * has nothing there, so an empty port (all ones) keeps console behaviour.
 *
 * Read:  bits 7-6 = 01 when the port is there.
 *        bit 0: fast disc loading.
 *        bit 1: present the game partition as a read-only hard-disk volume.
 *        bit 2: full XGD1 without SS, exposing read-only drive queries.
 * Write: 0..9 before a dashboard request describe the last failed
 *        disc root open (1 no media, 2 other) or D: create (3 collision,
 *        4 unsupported, 5 other), or DVD diagnostic (6 CHECK CONDITION,
 *        7 transport error, 8 control data unavailable, 9 startup disc
 *        check followed immediately by a dashboard exit). Zero clears it.
 *        0x80 | reason: the title asked for the Xbox dashboard (reason as
 *        in LaunchData, 0x7f for any reason above 126). Coppermine pauses
 *        the machine and offers to restart the game or quit. */
#ifndef FW_HOST_OPTIONS_H
#define FW_HOST_OPTIONS_H

#include <stdbool.h>
#include <stdint.h>

#define HOST_DISC_CONTROL_UNAVAILABLE 8
#define HOST_DISC_CHECK_FAILED 9

bool host_options_present(void);
bool host_options_fast_disc(void);
bool host_options_virtual_volume(void);
bool host_options_xgd1(void);
/* Tell Coppermine the title asked for the dashboard. False when the port
 * isn't there (stock QEMU, a console). */
bool host_options_report_dashboard(uint32_t reason, uint8_t detail);

#endif
