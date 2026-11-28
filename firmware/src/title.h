/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_TITLE_H
#define FW_TITLE_H

#include <stdbool.h>

/* Queue the linked smoke title. Run the scheduler after this returns. */
bool title_start(void);

#endif
