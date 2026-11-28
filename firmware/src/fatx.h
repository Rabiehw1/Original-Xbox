/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_FATX_H
#define FW_FATX_H

#include <stdint.h>

#define FATX_SECTOR_SIZE 512u
#define FATX_XBOX_C_START (0x8CA80000u / FATX_SECTOR_SIZE)
#define FATX_XBOX_C_SECTORS (0x1F400000u / FATX_SECTOR_SIZE)

enum fatx_status {
    FATX_OK = 0,
    FATX_INVALID = -1,
    FATX_IO = -2,
    FATX_NOT_FOUND = -3,
    FATX_CORRUPT = -4,
};

/* Read one 512-byte partition-relative sector. Return 0 on success. */
typedef int (*fatx_read_sector_fn)(void *context, uint32_t lba, void *buffer);

typedef int (*fatx_write_sector_fn)(void *context, uint32_t lba, const void *data);

struct fatx_volume {
    fatx_read_sector_fn read_sector;
    void *context;
    uint32_t sector_count;
    uint32_t sectors_per_cluster;
    uint32_t fat_entry_size;
    uint32_t first_data_sector;
    uint32_t cluster_count;
    uint32_t root_cluster;
};

struct fatx_file {
    const struct fatx_volume *volume;
    uint32_t first_cluster;
    uint32_t size;
};

/* Mount an original Xbox FATX16 or FATX32 hard-drive volume read-only. */
int fatx_mount(struct fatx_volume *volume, uint32_t sector_count,
               fatx_read_sector_fn read_sector, void *context);

/* Look up a regular file by partition-relative path. Both slash styles and
 * ASCII case-insensitive matching are supported. Keep volume alive while
 * using the resulting file handle. */
int fatx_open(const struct fatx_volume *volume, const char *path,
              struct fatx_file *file);

/* Read exactly size bytes. Reads that extend beyond EOF fail. On an I/O or
 * filesystem error, the caller must discard any bytes already copied. */
int fatx_read(const struct fatx_file *file, uint32_t offset, void *buffer,
              uint32_t size);

/* Overwrite bytes in an existing extent without changing its FAT or size.
 * The caller must serialize filesystem writes. */
int fatx_overwrite(const struct fatx_file *file, uint32_t offset, const void *data,
                   uint32_t size, fatx_write_sector_fn writer, uint32_t *written);

#endif
