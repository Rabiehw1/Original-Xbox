/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_HOMEBREW_H
#define FW_HOMEBREW_H

#include "homebrew-api.h"

const struct coppermine_homebrew_api *homebrew_get_api(void);
void homebrew_finish(void);

/* Restore the firmware's header and text console after a title exits. */
void boot_screen_restore(void);

#endif
