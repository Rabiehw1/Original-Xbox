/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_EXPORTS_H
#define FW_XBOX_EXPORTS_H

#include <stdint.h>

uint32_t xbox_export_address(uint32_t ordinal);
void xbox_exports_finish(void);
void xbox_exports_restore_boot_screen(void);

#endif
