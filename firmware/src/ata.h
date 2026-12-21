/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_ATA_H
#define FW_ATA_H

#include <stdint.h>
#include <stdbool.h>

#define ATA_SECTOR_SIZE 512u
#define ATAPI_BLOCK_SIZE 2048u
#define ATAPI_DVD_AUTH_BYTES 28u

enum ata_result {
    ATA_OK,
    ATA_ABSENT,
    ATA_UNSUPPORTED,
    ATA_TIMEOUT,
    ATA_IO_ERROR,
    ATA_RANGE,
    ATA_BUSY,
    ATA_LOCKED,
};

/* Discover the primary master after PCI enumeration and timer setup. */
enum ata_result ata_init(void);

/* Number of 512-byte sectors addressable with LBA28, or zero before init. */
uint32_t ata_sector_count(void);

/* Read count consecutive sectors into a caller-owned buffer. A failed
 * request may leave the buffer partially filled. Call from task context. */
enum ata_result ata_read_sectors(uint32_t lba, uint32_t count, void *buffer);

/* Write count consecutive sectors from a caller-owned buffer, then wait for
 * the drive to accept them. Call ata_flush to commit its write cache. */
enum ata_result ata_write_sectors(uint32_t lba, uint32_t count,
                                  const void *buffer);
enum ata_result ata_flush(void);
/* Write zeros over count sectors from lba with as few commands as the
 * drive allows (48-bit DMA). ATA_UNSUPPORTED: the caller writes them. */
enum ata_result ata_write_zeros(uint32_t lba, uint32_t count);

/* Probe the primary-slave optical drive and read 2048-byte blocks. */
enum ata_result atapi_capacity(uint32_t *blocks);
enum ata_result atapi_read_block(uint32_t lba, void *buffer);
/* Consecutive blocks; by bus-master DMA where the channel allows it. */
#define ATAPI_READ_MAX_BLOCKS 64u
enum ata_result atapi_read_blocks(uint32_t lba, uint32_t count, void *buffer);
bool ata_set_cache_pages(uint32_t pages);
uint32_t ata_cache_pages(void);
void ata_invalidate_cache(void);
/* ATAPI data-in or standard MODE SELECT (10) data-out; distinguish device CHECK from a transport failure. */
enum ata_result atapi_pass_through(const uint8_t packet[12], void *buffer,
                              unsigned bytes, unsigned *actual,
                              bool *check, uint8_t sense[3]);

const char *ata_result_string(enum ata_result result);

#endif
