/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "dvd-timing.h"
#include "ata.h"

/* Xbox DVD drives sustain up to 5x on game data. Model a 512 KiB drive
 * buffer, reserving up to half for read-ahead while the drive is idle.
 * Keep a nonzero command time, including on cache hits, so a successful
 * synchronous read still yields. Mechanical seeks retain their own delay. */
#define DVD_BYTES_PER_MS 6250u
#define DVD_CACHE_BLOCKS (512u * 1024u / ATAPI_BLOCK_SIZE)
#define DVD_READ_AHEAD_BLOCKS (DVD_CACHE_BLOCKS / 2u)
#define DVD_SEEK_MIN_MS 20u
#define DVD_SEEK_SPAN_MS 130u

static uint32_t isqrt(uint32_t value)
{
    uint32_t result = 0;
    for (uint32_t bit = 1u << 30; bit; bit >>= 2) {
        if (value >= result + bit) {
            value -= result + bit;
            result = (result >> 1) + bit;
        } else {
            result >>= 1;
        }
    }
    return result;
}

static uint32_t transfer_ms(uint32_t blocks)
{
    /* 3125 sectors take 1024 ms. Split whole groups off to avoid overflow. */
    return blocks / 3125u * 1024u +
           (blocks % 3125u * 1024u + 3124u) / 3125u;
}

static uint32_t seek_ms(uint32_t distance, uint32_t span)
{
    if (span > UINT32_MAX / 1000u) {
        distance >>= 10;
        span >>= 10;
    }
    uint32_t ratio = distance * 1000u / span;
    return DVD_SEEK_MIN_MS + DVD_SEEK_SPAN_MS * isqrt(ratio * 1000u) / 1000u;
}

static void advance_head(struct dvd_timing *drive, uint32_t end)
{
    drive->head = end;
    if (end - drive->cache_start > DVD_CACHE_BLOCKS) {
        drive->cache_start = end - DVD_CACHE_BLOCKS;
    }
}

uint64_t dvd_schedule_read(struct dvd_timing *drive, uint32_t blocks,
                           uint32_t first, uint32_t count, uint64_t now,
                           uint32_t *service_ms)
{
    drive->next_byte = 0;
    uint64_t start = drive->ready_at > now ? drive->ready_at : now;
    if (drive->reads && now > drive->ready_at) {
        uint64_t idle_ms = now - drive->ready_at;
        uint32_t budget = drive->prefetch_end - drive->head;
        if (idle_ms < transfer_ms(budget)) {
            budget = (uint32_t)idle_ms * DVD_BYTES_PER_MS / ATAPI_BLOCK_SIZE;
        }
        advance_head(drive, drive->head + budget);
    }

    uint32_t end = first + count;
    uint32_t ms = 1;
    if (first >= drive->cache_start && end <= drive->head) {
        drive->cache_hits++;
    } else {
        uint32_t next = drive->head;
        if (first < drive->cache_start || first > next) {
            uint32_t distance = first > next ? first - next : next - first;
            uint32_t seek = seek_ms(distance, blocks);
            if (first < next || distance > DVD_READ_AHEAD_BLOCKS ||
                transfer_ms(distance) >= seek) {
                ms = seek;
                drive->seeks++;
                drive->cache_start = first;
                next = first;
            } else {
                ms = 0;
            }
        } else {
            ms = 0;
        }
        ms += transfer_ms(end - next);
        advance_head(drive, end);
    }
    uint32_t ahead = blocks - end;
    if (ahead > DVD_READ_AHEAD_BLOCKS) {
        ahead = DVD_READ_AHEAD_BLOCKS;
    }
    if (end + ahead > drive->prefetch_end || end == drive->head) {
        drive->prefetch_end = end + ahead;
    }
    if (drive->fast) {
        ms = 1;
    }
    drive->reads++;
    drive->service_ms += ms;
    drive->ready_at = start + ms;
    *service_ms = ms;
    return drive->ready_at;
}

uint64_t dvd_schedule_file_read(struct dvd_timing *drive, uint32_t blocks,
                                uint64_t offset, uint32_t size, int synchronous,
                                uint64_t now, uint32_t *service_ms)
{
    uint32_t first = offset / ATAPI_BLOCK_SIZE;
    uint32_t last = (offset + size - 1) / ATAPI_BLOCK_SIZE;
    /* A parser can consume one buffered sector a few bytes at a time.
     * Charge the command once. Always schedule a new sector, a seek,
     * a repeated read or an overlapped request through the drive model. */
    if (drive->fast && synchronous && offset == drive->next_byte &&
        offset % ATAPI_BLOCK_SIZE && first == last && now >= drive->ready_at) {
        drive->next_byte += size;
        *service_ms = 0;
        return now;
    }
    uint64_t done = dvd_schedule_read(drive, blocks, first, last - first + 1,
                                      now, service_ms);
    if (drive->fast && synchronous) {
        drive->next_byte = offset + size;
    }
    return done;
}
