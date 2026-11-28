/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBE_H
#define FW_XBE_H

#include <stdint.h>

enum xbe_read_result {
    XBE_READ_OK,
    XBE_READ_IO,
    XBE_READ_CORRUPT,
};

struct xbe_source {
    uint32_t size;
    const void *context;
    enum xbe_read_result (*read)(const void *context, uint32_t offset,
                                 void *buffer, uint32_t size);
};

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
enum xbe_result xbe_launch(const struct xbe_source *file, uint32_t *exit_code);
const char *xbe_result_string(enum xbe_result result);

#endif
