/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_STORAGE_H
#define FW_STORAGE_H

#include <stdbool.h>

/* Queue disc boot, with the HDD fixture as a fallback. */
bool storage_start(void);

#endif
