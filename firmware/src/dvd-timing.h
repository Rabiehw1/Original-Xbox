/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_DVD_TIMING_H
#define FW_DVD_TIMING_H

#include <stdint.h>

struct dvd_timing {
    uint64_t ready_at, service_ms;
    uint32_t head, cache_start, prefetch_end;
    uint32_t reads, seeks, cache_hits;
};

/* Schedule a nonempty read within the medium. The caller serializes calls
 * and supplies an emulated clock in milliseconds. */
uint64_t dvd_schedule_read(struct dvd_timing *drive, uint32_t blocks,
                           uint32_t first, uint32_t count, uint64_t now,
                           uint32_t *service_ms);

#endif
