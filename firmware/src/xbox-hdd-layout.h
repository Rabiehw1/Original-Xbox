/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef XBOX_HDD_LAYOUT_H
#define XBOX_HDD_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>
#include "fatx.h"

/* Stock partitions from xboxdevwiki.net/Hard_Drive, in FATX sectors. */
enum { XBOX_HDD_PARTITION_COUNT = 6 };

struct xbox_hdd_partition {
    uint32_t start, sectors;
    bool writable;
};

static const struct xbox_hdd_partition
    xbox_hdd_partitions[XBOX_HDD_PARTITION_COUNT] = {
        [1] = { 0xABE80000u / FATX_SECTOR_SIZE,
                0x1312D6000ull / FATX_SECTOR_SIZE, true }, /* E: */
        [2] = { 0x8CA80000u / FATX_SECTOR_SIZE, 0x1F400000u / FATX_SECTOR_SIZE,
                false }, /* C: */
        [3] = { 0x00080000u / FATX_SECTOR_SIZE, 0x2EE00000u / FATX_SECTOR_SIZE,
                true }, /* X: */
        [4] = { 0x2EE80000u / FATX_SECTOR_SIZE, 0x2EE00000u / FATX_SECTOR_SIZE,
                true }, /* Y: */
        [5] = { 0x5DC80000u / FATX_SECTOR_SIZE, 0x2EE00000u / FATX_SECTOR_SIZE,
                true }, /* Z: */
    };

#endif
