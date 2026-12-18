/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_FATX_H
#define FW_FATX_H

#include <stdint.h>

#define FATX_SECTOR_SIZE 512u
#define FATX_HEADER_SECTORS 8u

/*
 * The FAT starts after the 4 KiB header and is padded to 4 KiB.
 * FAT[0] is reserved. Table geometry uses the full partition size.
 */
static inline uint32_t fatx_entry_bytes(uint32_t sectors,
                                        uint32_t sectors_per_cluster)
{
    return sectors / sectors_per_cluster + 1 < 0xfff0u ? 2 : 4;
}

static inline uint32_t fatx_data_start(uint32_t sectors,
                                        uint32_t sectors_per_cluster)
{
    uint32_t entries = sectors / sectors_per_cluster + 1;
    uint32_t entry_bytes = fatx_entry_bytes(sectors, sectors_per_cluster);
    uint32_t fat_pages = (entries * entry_bytes + 4095) / 4096;
    return (1 + fat_pages) * FATX_HEADER_SECTORS;
}

enum fatx_status {
    FATX_OK = 0,
    FATX_INVALID = -1,
    FATX_IO = -2,
    FATX_NOT_FOUND = -3,
    FATX_CORRUPT = -4,
    FATX_EXISTS = -5,
    FATX_FULL = -6,
    FATX_READ_ONLY = -7,
    FATX_NOT_EMPTY = -8,
    FATX_IS_DIRECTORY = -9,
    FATX_NOT_DIRECTORY = -10,
    FATX_PATH_NOT_FOUND = -11,  /* a component before the final name */
};

/* Read one or write several consecutive 512-byte partition-relative
 * sectors. Return 0 on success. */
typedef int (*fatx_read_sector_fn)(void *context, uint32_t lba, void *buffer);
typedef int (*fatx_write_sectors_fn)(void *context, uint32_t lba,
                                     uint32_t count, const void *buffer);

struct fatx_volume {
    fatx_read_sector_fn read_sector;
    void *context;
    int (*read_sectors)(void *context, uint32_t lba, uint32_t count, void *buffer);
    uint32_t sector_count;
    uint32_t sectors_per_cluster;
    uint32_t fat_entry_size;
    uint32_t first_data_sector;
    uint32_t cluster_count;
    uint32_t root_cluster;
    /* Writable volumes only: */
    fatx_write_sectors_fn write_sectors;
    /* Optional: write zeros over count sectors without a buffer. Return 0
     * on success, 1 if not possible (zeros are then written from a
     * buffer), negative on an I/O error. */
    int (*write_zeros)(void *context, uint32_t lba, uint32_t count);
    uint32_t free_hint;          /* where the next free-cluster search starts */
    uint32_t free_count;         /* valid when free_known */
    int free_known;
};

/* A file or directory found on a volume, with the location of its 64-byte
 * directory entry so size and first cluster can be updated. The root
 * directory has dirent_lba == 0. */
struct fatx_chain {
    uint32_t cluster, checkpoint, steps;
};

struct fatx_entry {
    /* Last verified cluster, used for sequential data transfers. */
    struct fatx_chain cursor;
    uint32_t cluster;
    uint32_t size;
    uint8_t attributes;
    uint32_t dirent_lba;
    uint16_t dirent_offset;
    uint32_t times[3];           /* created, modified, accessed (FAT format) */
};

#define FATX_ATTR_READ_ONLY 0x01u
#define FATX_ATTR_DIRECTORY 0x10u
#define FATX_NAME_MAX 42u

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

/* Mount for writing: as fatx_mount, plus a sector writer. */
int fatx_mount_rw(struct fatx_volume *volume, uint32_t sector_count,
                  fatx_read_sector_fn read_sector,
                  fatx_write_sectors_fn write_sectors, void *context);

/* Find a file or directory. An empty path (or only separators) is the
 * root directory. */
int fatx_lookup(const struct fatx_volume *volume, const char *path,
                uint32_t length, struct fatx_entry *entry);

/* Create name (no separators) in directory parent. Directories get one
 * cluster of end-of-directory markers; files start empty. timestamp is a
 * FAT date/time (date << 16 | time). */
int fatx_create(struct fatx_volume *volume, const struct fatx_entry *parent,
                const char *name, uint32_t length, int directory,
                uint32_t timestamp, struct fatx_entry *entry);

/* Read from or write to a file entry. Writes past the end extend the file,
 * zero-filling any gap, and update the directory entry. */
int fatx_read_entry(const struct fatx_volume *volume,
                    struct fatx_entry *entry, uint32_t offset,
                    void *buffer, uint32_t size);
int fatx_write(struct fatx_volume *volume, struct fatx_entry *entry,
               uint32_t offset, const void *buffer, uint32_t size,
               uint32_t timestamp);

/* Grow (zero-filled) or shrink a file. */
int fatx_set_size(struct fatx_volume *volume, struct fatx_entry *entry,
                  uint32_t size, uint32_t timestamp);

/* Move a regular file within one volume, optionally replacing a file. */
int fatx_move_file(struct fatx_volume *volume, struct fatx_entry *entry,
                   const struct fatx_entry *parent, const char *name,
                   uint32_t length, int replace);

/* Rename a file or directory in place, within its parent directory. Fails
 * with FATX_EXISTS if the parent already holds the new name. */
int fatx_rename(struct fatx_volume *volume, const struct fatx_entry *parent,
                const struct fatx_entry *entry, const char *name,
                uint32_t length);

/* Delete a file, or an empty directory. */
int fatx_delete(struct fatx_volume *volume, const struct fatx_entry *entry);

/* Enumerate a directory: *index is the slot to start at and is advanced
 * past the returned entry. name gets length bytes (not terminated). */
int fatx_next_entry(const struct fatx_volume *volume,
                    const struct fatx_entry *directory, uint32_t *index,
                    char name[FATX_NAME_MAX], uint32_t *length,
                    struct fatx_entry *entry);

/* Free clusters on the volume (counted once, then kept up to date). */
int fatx_free_clusters(struct fatx_volume *volume, uint32_t *count);
/* Use a caller-supplied scratch buffer for sequential FAT reads. */
int fatx_free_clusters_buffered(struct fatx_volume *volume, uint32_t *count,
                                uint8_t *buffer, uint32_t buffer_sectors);

/* As fatx_set_size, but growing does not write zeros: the caller keeps
 * track of which bytes past the old size have not been written yet and
 * either returns zeros for them or fills them with fatx_zero_range. */
int fatx_set_size_lazy(struct fatx_volume *volume, struct fatx_entry *entry,
                       uint32_t size, uint32_t timestamp);
/* Zero an existing range. Optional RAM scratch batches adjacent sectors. */
int fatx_zero_range(struct fatx_volume *volume, const struct fatx_entry *entry,
                    uint32_t offset, uint32_t length, void *scratch, uint32_t scratch_size);

#endif
