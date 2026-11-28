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

/* Reserve the legacy homebrew load area before other allocations can land
 * there. The standard XBE area is already excluded by the page allocator.
 * Returns 0 on success. Call once after mm_init(). */
int xbe_reserve(void);

/* Run a trusted XBE at 0x00010000 (retail/debug) or 0x01000000 (legacy)
 * in the current kernel task. On success, exit_code receives its return. */
enum xbe_result xbe_launch(const struct fatx_file *file, uint32_t *exit_code);
const char *xbe_result_string(enum xbe_result result);

#endif
