/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_KTEST_H
#define FW_KTEST_H

#include <stdbool.h>

/* Queue the kernel self-test task. Results appear in the boot log. */
bool ktest_start(void);

#endif
