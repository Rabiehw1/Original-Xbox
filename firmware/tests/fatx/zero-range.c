/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test: cc zero-range.c ../../src/fatx.c -o zero-range */
#include "../../src/fatx.h"
#include <assert.h>
#include <string.h>

enum { SECTORS = 128, DATA = 16, CLUSTER = 4 * FATX_SECTOR_SIZE };
static unsigned char image[SECTORS * FATX_SECTOR_SIZE], expected[sizeof(image)];
static const uint16_t chain[] = {2, 3, 4, 9, 10, 7, 8};
static unsigned largest_write, largest_zeros;
static int fail_write, zeros_mode;   /* 0 no hook, 1 hook writes, 2 hook declines */

static int read_sector(void *context, uint32_t lba, void *out)
{
    (void)context;
    assert(lba < SECTORS);
    memcpy(out, image + lba * FATX_SECTOR_SIZE, FATX_SECTOR_SIZE);
    return 0;
}

static int write_sectors(void *context, uint32_t lba, uint32_t count, const void *in)
{
    (void)context;
    assert(lba < SECTORS && count <= SECTORS - lba);
    if (fail_write)
        return -1;
    if (count > largest_write)
        largest_write = count;
    memcpy(image + lba * FATX_SECTOR_SIZE, in, count * FATX_SECTOR_SIZE);
    return 0;
}

static int write_zeros(void *context, uint32_t lba, uint32_t count)
{
    (void)context;
    assert(lba < SECTORS && count <= SECTORS - lba);
    if (zeros_mode == 2)
        return 1;
    if (fail_write)
        return -1;
    if (count > largest_zeros)
        largest_zeros = count;
    memset(image + lba * FATX_SECTOR_SIZE, 0, count * FATX_SECTOR_SIZE);
    return 0;
}

static void check_range(unsigned offset, unsigned length, unsigned scratch_size)
{
    struct fatx_volume v = { .read_sector = read_sector, .write_sectors = write_sectors,
        .write_zeros = zeros_mode ? write_zeros : NULL,
        .sector_count = SECTORS, .sectors_per_cluster = 4, .fat_entry_size = 2,
        .first_data_sector = DATA, .cluster_count = (SECTORS - DATA) / 4 };
    struct fatx_entry f = { .cluster = chain[0], .size = sizeof(chain) / sizeof(chain[0]) * CLUSTER };
    unsigned char scratch[3 * CLUSTER];
    assert(scratch_size <= sizeof(scratch));
    memset(scratch, 0xcd, sizeof(scratch));
    memset(image, 0xa5, sizeof(image));
    for (unsigned i = 0; i < sizeof(chain) / sizeof(chain[0]); i++) {
        unsigned next = i + 1 == sizeof(chain) / sizeof(chain[0]) ? 0xffff : chain[i + 1];
        unsigned char *fat = image + FATX_HEADER_SECTORS * FATX_SECTOR_SIZE + chain[i] * 2;
        fat[0] = (unsigned char)next;
        fat[1] = (unsigned char)(next >> 8);
    }
    memcpy(expected, image, sizeof(image));
    for (unsigned i = offset; i < offset + length; i++) {
        unsigned pos = DATA * FATX_SECTOR_SIZE + (chain[i / CLUSTER] - 1) * CLUSTER + i % CLUSTER;
        expected[pos] = 0;
    }
    largest_write = largest_zeros = 0;
    assert(fatx_zero_range(&v, &f, offset, length, scratch_size ? scratch : NULL,
                           scratch_size) == FATX_OK);
    assert(memcmp(expected, image, sizeof(image)) == 0);
    if (!zeros_mode && scratch_size == sizeof(scratch) && offset == 0 && length >= sizeof(scratch))
        assert(largest_write == sizeof(scratch) / FATX_SECTOR_SIZE);
    /* Zero writes run across adjacent clusters: 2, 3, 4 is 12 sectors. */
    if (zeros_mode == 1 && offset == 0 && length >= 3 * CLUSTER)
        assert(largest_zeros == 3 * CLUSTER / FATX_SECTOR_SIZE);
    assert(fatx_zero_range(&v, &f, f.size, 1, scratch, sizeof(scratch)) == FATX_INVALID);
    fail_write = 1;
    assert(fatx_zero_range(&v, &f, 0, CLUSTER, scratch, sizeof(scratch)) == FATX_IO);
    fail_write = 0;
}

int main(void)
{
    for (zeros_mode = 0; zeros_mode < 3; zeros_mode++) {
        check_range(0, 7 * CLUSTER, 3 * CLUSTER);
        check_range(17, 7 * CLUSTER - 49, 3 * CLUSTER);
        check_range(345, 5 * CLUSTER + 7, CLUSTER + 13);
        check_range(37, 7 * CLUSTER - 89, 0);
        check_range(7 * CLUSTER, 0, CLUSTER);
    }
    return 0;
}
