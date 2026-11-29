/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_IO_TRACE_H
#define FW_XBOX_IO_TRACE_H

#include <stdint.h>

void xbox_io_trace_reset(void);
void xbox_io_trace_dump(void);
void xbox_io_trace_record(const char *operation, uint32_t caller,
                          uint32_t handle, uint32_t argument,
                          uint32_t status, uint32_t information);

/* Use at the exported entry point to capture the title's return address. */
#define XBOX_IO_TRACE(operation, handle, argument, status, information) \
    xbox_io_trace_record(operation, (uintptr_t)__builtin_return_address(0), \
                         handle, argument, status, information)

#endif
