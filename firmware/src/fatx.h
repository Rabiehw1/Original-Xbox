/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_FATX_H
#define FW_FATX_H

#include <stdint.h>

#define FATX_SECTOR_SIZE 512u

enum fatx_status {
    FATX_OK = 0,
    FATX_INVALID = -1,
    FATX_IO = -2,
    FATX_NOT_FOUND = -3,
    FATX_CORRUPT = -4,
    FATX_NO_SPACE = -5,
    FATX_NOT_DIRECTORY = -6,
    FATX_IS_DIRECTORY = -7,
};

/* Read one 512-byte partition-relative sector. Return 0 on success. */
typedef int (*fatx_read_sector_fn)(void *context, uint32_t lba, void *buffer);

typedef int (*fatx_write_sector_fn)(void *context, uint32_t lba, const void *buffer);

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

/* Count unallocated data clusters in a mounted volume. */
int fatx_count_free(const struct fatx_volume *volume, uint32_t *free_clusters);

/* Look up a regular file by partition-relative path. Both slash styles and
 * ASCII case-insensitive matching are supported. Keep volume alive while
 * using the resulting file handle. */
int fatx_open(const struct fatx_volume *volume, const char *path,
              struct fatx_file *file);

/* Resolve a directory from a starting cluster. A zero start uses the root.
 * With a writer, create the final component if absent and return 1. */
int fatx_open_directory(const struct fatx_volume *volume, uint32_t start,
                        const char *path, uint32_t length,
                        fatx_write_sector_fn writer, uint32_t *cluster);

struct fatx_save {
    uint32_t sector, offset;
};

int fatx_open_save(const struct fatx_volume *volume, uint32_t start,
                   const char *path, uint32_t length,
                   fatx_write_sector_fn writer, struct fatx_save *save);
int fatx_load_save(const struct fatx_volume *volume, const struct fatx_save *save,
                   struct fatx_file *file);
int fatx_write_save(const struct fatx_volume *volume, const struct fatx_save *save,
                    uint32_t offset, const void *data, uint32_t length,
                    fatx_write_sector_fn writer);

/* Read exactly size bytes. Reads that extend beyond EOF fail. On an I/O or
 * filesystem error, the caller must discard any bytes already copied. */
int fatx_read(const struct fatx_file *file, uint32_t offset, void *buffer,
              uint32_t size);

#endif
