/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_MM_COMPACT_H
#define FW_MM_COMPACT_H

#include <stdint.h>

/* Single-page private backing that has never exposed its frame number. */
#define MOVABLE_PAGE (UINT16_MAX - 1u)

/* Sliding window: among aligned candidates without fixed frames, choose
 * the one that needs the fewest page copies. */
static inline uint32_t compact_target(const uint16_t *run_lengths, uint32_t low,
                                      uint32_t high, uint32_t count, uint32_t stride)
{
    uint32_t start = low, moves = 0, best = 0, cost = UINT32_MAX;
    for (uint32_t i = low; i < high; i++) {
        if (run_lengths[i] && run_lengths[i] != MOVABLE_PAGE) {
            start = i + 1;
            moves = 0;
            continue;
        }
        moves += run_lengths[i] == MOVABLE_PAGE;
        if (i + 1 - start == count) {
            if (!(start & (stride - 1)) && moves < cost) {
                best = start;
                cost = moves;
            }
            moves -= run_lengths[start++] == MOVABLE_PAGE;
        }
    }
    return best;
}

#endif
