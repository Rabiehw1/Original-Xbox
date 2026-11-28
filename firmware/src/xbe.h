/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBE_H
#define FW_XBE_H

#include <stdint.h>

struct fatx_file;

enum xbe_result {
    XBE_OK,
    XBE_IO,
    XBE_FORMAT,
    XBE_UNSUPPORTED,
    XBE_NO_MEMORY,
    XBE_IMPORT,
    XBE_CORRUPT,
};

/* Reserve the fixed load area at boot, before other allocations can land
 * there. Returns 0 on success. Call once after mm_init(). */
int xbe_reserve(void);

/* Load and run a trusted native homebrew image in the current kernel task.
 * On success, exit_code receives the title's return value. */
enum xbe_result xbe_launch(const struct fatx_file *file, uint32_t *exit_code);
const char *xbe_result_string(enum xbe_result result);

#endif
