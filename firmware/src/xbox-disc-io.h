/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_DISC_IO_H
#define FW_XBOX_DISC_IO_H
#include <stdint.h>

void xbox_disc_set_media(uint32_t blocks);
uint32_t xbox_disc_export(uint32_t ordinal);

#endif
