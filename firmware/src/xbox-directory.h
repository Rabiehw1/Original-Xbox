/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_DIRECTORY_H
#define FW_XBOX_DIRECTORY_H
#include <stdint.h>

struct ansi_string {
    uint16_t length, capacity;
    const char *buffer;
};

/* NtQueryDirectoryFile captures the initial search expression on the handle. */
uint32_t xbox_directory_pattern(struct ansi_string **saved, const struct ansi_string *first);
#endif
