/* SPDX-License-Identifier: GPL-2.0-or-later */
/* From firmware: cc -Isrc tests/memory/compact.c -o compact-test */
#include <assert.h>
#include <stdio.h>
#include "mm-compact.h"
#include "mm.h"

static uint16_t pages[512];
static uint32_t seed = 13926;

static uint32_t draw(void)
{
    seed = seed * 1664525u + 1013904223u;
    return seed >> 8;
}

/* Exhaustively score each possible start, independently of the moving
 * window. The first minimum wins ties. */
static uint32_t reference(uint32_t low, uint32_t high, uint32_t count,
                          uint32_t stride)
{
    uint32_t best = 0, cost = UINT32_MAX;
    for (uint32_t i = low; i + count <= high; i++) {
        if (i % stride) {
            continue;
        }
        uint32_t moves = 0;
        for (uint32_t j = i; j < i + count; j++) {
            if (pages[j] && pages[j] != MOVABLE_PAGE) {
                moves = UINT32_MAX;
                break;
            }
            moves += pages[j] != 0;
        }
        if (moves < cost) {
            best = i;
            cost = moves;
        }
    }
    return best;
}

static uint32_t ram;
uint32_t mm_ram_bytes(void) { return ram; }

int main(void)
{
    /* No gap above identity mappings and no overlap with physical RAM. */
    for (ram = 64u << 20; ram <= MM_MAX_RAM_BYTES; ram *= 2) {
        assert(MM_RESERVE_BASE == ram);
        assert(!mm_reserve_address(ram - 1));
        assert(mm_reserve_address(ram));
        assert(mm_reserve_address(MM_RESERVE_LIMIT - 1));
        assert(!mm_reserve_address(MM_RESERVE_LIMIT));
        assert(!mm_reserve_address(0));
    }

    /* A 46-page hole can still miss a 45-page, 16 KiB-aligned request.
     * A movable neighbour allows the run to start at the next boundary. */
    pages[51] = 1;
    assert(!compact_target(pages, 5, 53, 45, 4));
    pages[51] = MOVABLE_PAGE;
    assert(compact_target(pages, 5, 53, 45, 4) == 8);
    pages[52] = UINT16_MAX;
    assert(!compact_target(pages, 5, 53, 45, 4));

    for (unsigned pass = 0; pass < 200000; pass++) {
        uint32_t low = 1 + draw() % 40, high = low + draw() % 360;
        uint32_t count = 1 + draw() % 65, stride = 1u << (draw() % 6);
        for (uint32_t i = low; i < high; i++) {
            uint32_t sample = draw() % 100;
            pages[i] = sample < 3 ? UINT16_MAX : sample < 6 ? 1 :
                       sample < 50 ? MOVABLE_PAGE : 0;
        }
        assert(compact_target(pages, low, high, count, stride) ==
               reference(low, high, count, stride));
    }
    puts("Aligned memory compaction tests passed");
}
