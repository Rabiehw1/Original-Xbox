/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Read-only FATX. On-disk fields and directory layout are described by
 * XboxDevWiki (https://xboxdevwiki.net/FATX) and Aerosoul's measurements
 * (https://aerosoul94.github.io/blog/2020/02/25/fatx-reading-and-recovery.html).
 * FAT geometry: https://free60.org/System-Software/Systems/FATX/
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fatx.h"

#define FATX_MAX_CLUSTERS   0x10000000u
#define FATX_DIRENT_SIZE    64u
#define FATX_MAX_NAME       42u
#define FATX_DIRECTORY      0x10u
#define FATX_END_OF_CHAIN   1

struct fatx_dirent {
    uint32_t cluster;
    uint32_t size;
    uint8_t attributes;
};

static uint32_t read_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static int valid_cluster(const struct fatx_volume *volume, uint32_t cluster)
{
    return cluster != 0 && cluster <= volume->cluster_count;
}

static int read_sector(const struct fatx_volume *volume, uint32_t lba,
                       void *buffer)
{
    if (lba >= volume->sector_count) {
        return FATX_CORRUPT;
    }
    return volume->read_sector(volume->context, lba, buffer) == 0
        ? FATX_OK : FATX_IO;
}

int fatx_mount(struct fatx_volume *volume, uint32_t sector_count,
               fatx_read_sector_fn reader, void *context)
{
    if (!volume || !reader || sector_count <= FATX_HEADER_SECTORS) {
        return FATX_INVALID;
    }

    uint8_t sector[FATX_SECTOR_SIZE];
    if (reader(context, 0, sector) != 0) {
        return FATX_IO;
    }
    if (sector[0] != 'F' || sector[1] != 'A' ||
        sector[2] != 'T' || sector[3] != 'X') {
        return FATX_INVALID;
    }

    uint32_t sectors_per_cluster = read_le32(sector + 8);
    if (sectors_per_cluster < FATX_HEADER_SECTORS ||
        sectors_per_cluster > 128 ||
        (sectors_per_cluster & (sectors_per_cluster - 1)) != 0) {
        return FATX_CORRUPT;
    }

    uint32_t entry_size = fatx_entry_bytes(sector_count, sectors_per_cluster);
    uint32_t first_data_sector = fatx_data_start(sector_count,
                                                 sectors_per_cluster);
    if (first_data_sector >= sector_count) {
        return FATX_CORRUPT;
    }
    uint32_t cluster_count = (sector_count - first_data_sector) /
                             sectors_per_cluster;
    uint32_t root_cluster = read_le32(sector + 12);
    if (cluster_count > FATX_MAX_CLUSTERS || root_cluster == 0 ||
        root_cluster > cluster_count) {
        return FATX_CORRUPT;
    }

    *volume = (struct fatx_volume) {
        .read_sector = reader,
        .context = context,
        .sector_count = sector_count,
        .sectors_per_cluster = sectors_per_cluster,
        .fat_entry_size = entry_size,
        .first_data_sector = first_data_sector,
        .cluster_count = cluster_count,
        .root_cluster = root_cluster,
    };
    return FATX_OK;
}

static int advance_chain_cached(const struct fatx_volume *volume,
                                struct fatx_chain *chain, uint8_t *sector,
                                uint32_t *cached_lba)
{
    uint32_t entry = chain->cluster * volume->fat_entry_size;
    uint32_t lba = FATX_HEADER_SECTORS + entry / FATX_SECTOR_SIZE;
    if (*cached_lba != lba) {
        int status = read_sector(volume, lba, sector);
        if (status != FATX_OK) {
            return status;
        }
        *cached_lba = lba;
    }

    const uint8_t *value = sector + (entry % FATX_SECTOR_SIZE);
    uint32_t next;
    uint32_t end;
    if (volume->fat_entry_size == 2) {
        next = (uint32_t)value[0] | ((uint32_t)value[1] << 8);
        end = 0xFFFFu;
    } else {
        next = read_le32(value);
        end = UINT32_MAX;
    }
    if (next == end) {
        return FATX_END_OF_CHAIN;
    }
    if (!valid_cluster(volume, next) || next == chain->checkpoint ||
        ++chain->steps >= volume->cluster_count) {
        return FATX_CORRUPT;
    }

    /* Check the traversed chain for loops without extra sector reads.
     * Double the interval between checkpoint updates each time. */
    if ((chain->steps & (chain->steps + 1)) == 0) {
        chain->checkpoint = next;
    }
    chain->cluster = next;
    return FATX_OK;
}

static int advance_chain(const struct fatx_volume *volume,
                         struct fatx_chain *chain, uint8_t *sector)
{
    uint32_t cached_lba = UINT32_MAX;
    return advance_chain_cached(volume, chain, sector, &cached_lba);
}

static unsigned char ascii_fold(unsigned char ch)
{
    if (ch >= 'A' && ch <= 'Z') {
        return ch + ('a' - 'A');
    }
    return ch;
}

static int name_matches(const uint8_t *entry, const char *name, uint32_t size)
{
    for (uint32_t i = 0; i < size; i++) {
        if (ascii_fold(entry[i]) != ascii_fold((unsigned char)name[i])) {
            return 0;
        }
    }
    return 1;
}

static uint32_t cluster_sector(const struct fatx_volume *volume,
                               uint32_t cluster)
{
    return volume->first_data_sector +
           (cluster - 1) * volume->sectors_per_cluster;
}

static int lookup_dir(const struct fatx_volume *volume, uint32_t cluster,
                      const char *name, uint32_t size,
                      struct fatx_dirent *found)
{
    if (cluster == 0) {
        return FATX_NOT_FOUND;
    }
    if (!valid_cluster(volume, cluster)) {
        return FATX_CORRUPT;
    }

    struct fatx_chain chain = {.cluster = cluster, .checkpoint = cluster};
    uint8_t sector[FATX_SECTOR_SIZE];
    int status;
    do {
        uint32_t lba = cluster_sector(volume, chain.cluster);
        for (uint32_t s = 0; s < volume->sectors_per_cluster; s++) {
            status = read_sector(volume, lba + s, sector);
            if (status != FATX_OK) {
                return status;
            }
            for (uint32_t i = 0; i < sizeof sector; i += FATX_DIRENT_SIZE) {
                const uint8_t *entry = sector + i;
                uint8_t length = entry[0];
                if (length == 0 || length == 0xFF) {
                    return FATX_NOT_FOUND;
                }
                if (length == 0xE5) {
                    continue;
                }
                if (length > FATX_MAX_NAME) {
                    return FATX_CORRUPT;
                }
                if (length == size && name_matches(entry + 2, name, size)) {
                    found->attributes = entry[1];
                    found->cluster = read_le32(entry + 44);
                    found->size = read_le32(entry + 48);
                    return FATX_OK;
                }
            }
        }
        status = advance_chain(volume, &chain, sector);
    } while (status == FATX_OK);
    return status == FATX_END_OF_CHAIN ? FATX_NOT_FOUND : status;
}

static int separator(char ch)
{
    return ch == '/' || ch == '\\';
}

int fatx_open(const struct fatx_volume *volume, const char *path,
              struct fatx_file *file)
{
    if (!volume || !volume->read_sector || !path || !file) {
        return FATX_INVALID;
    }

    uint32_t directory = volume->root_cluster;
    while (separator(*path)) {
        path++;
    }
    for (;;) {
        uint32_t length = 0;
        while (path[length] && !separator(path[length])) {
            if (length == FATX_MAX_NAME || path[length] == ':') {
                return FATX_INVALID;
            }
            length++;
        }
        if (length == 0 || (length == 1 && path[0] == '.') ||
            (length == 2 && path[0] == '.' && path[1] == '.')) {
            return FATX_INVALID;
        }

        struct fatx_dirent entry;
        int status = lookup_dir(volume, directory, path, length, &entry);
        if (status != FATX_OK) {
            return status;
        }
        path += length;
        if (*path == '\0') {
            if (entry.attributes & FATX_DIRECTORY) {
                return FATX_NOT_FOUND;
            }
            uint32_t cluster_bytes = volume->sectors_per_cluster *
                                     FATX_SECTOR_SIZE;
            if ((entry.cluster != 0 || entry.size != 0) &&
                !valid_cluster(volume, entry.cluster)) {
                return FATX_CORRUPT;
            }
            if (entry.size != 0 &&
                (entry.size - 1) / cluster_bytes >= volume->cluster_count) {
                return FATX_CORRUPT;
            }
            *file = (struct fatx_file) {volume, entry.cluster, entry.size};
            return FATX_OK;
        }
        if (!(entry.attributes & FATX_DIRECTORY)) {
            return FATX_NOT_FOUND;
        }
        directory = entry.cluster;
        while (separator(*path)) {
            path++;
        }
    }
}

/* Resume a previously verified portion of this chain on forward seeks. */
static int seek_chain(const struct fatx_volume *volume, uint32_t first,
                      uint32_t index, struct fatx_chain *chain, uint8_t *sector)
{
    if (!valid_cluster(volume, first)) {
        return FATX_CORRUPT;
    }
    if (!chain->cluster || index < chain->steps) {
        *chain = (struct fatx_chain){.cluster = first, .checkpoint = first};
    }
    uint32_t cached_lba = UINT32_MAX;
    while (chain->steps < index) {
        int status = advance_chain_cached(volume, chain, sector, &cached_lba);
        if (status != FATX_OK) {
            return status == FATX_END_OF_CHAIN ? FATX_CORRUPT : status;
        }
    }
    return FATX_OK;
}

static int read_file(const struct fatx_file *file, uint32_t offset, void *buffer,
                     uint32_t size, struct fatx_chain *cursor)
{
    if (!file || !file->volume || !file->volume->read_sector ||
        (!buffer && size != 0) || offset > file->size ||
        size > file->size - offset) {
        return FATX_INVALID;
    }
    if (size == 0) {
        return FATX_OK;
    }
    int reaches_eof = size == file->size - offset;

    const struct fatx_volume *volume = file->volume;
    if (!valid_cluster(volume, file->first_cluster)) {
        return FATX_CORRUPT;
    }
    struct fatx_chain chain = *cursor;
    uint32_t cluster_bytes = volume->sectors_per_cluster * FATX_SECTOR_SIZE;
    uint8_t sector[FATX_SECTOR_SIZE];
    int status = seek_chain(volume, file->first_cluster, offset / cluster_bytes,
                            &chain, sector);
    if (status != FATX_OK) {
        return status;
    }
    offset %= cluster_bytes;
    uint8_t *output = buffer;
    while (size != 0) {
        uint32_t lba = cluster_sector(volume, chain.cluster) +
                       offset / FATX_SECTOR_SIZE;
        uint32_t start = offset % FATX_SECTOR_SIZE;
        uint32_t bytes = FATX_SECTOR_SIZE - start;
        if (bytes > size) {
            bytes = size;
        }
        if (!start && size >= 2 * FATX_SECTOR_SIZE && volume->read_sectors) {
            uint32_t span = size < cluster_bytes - offset ? size : cluster_bytes - offset;
            uint32_t count = span / FATX_SECTOR_SIZE;
            if (volume->read_sectors(volume->context, lba, count, output)) {
                return FATX_IO;
            }
            bytes = count * FATX_SECTOR_SIZE;
        } else {
            status = read_sector(volume, lba, sector);
            if (status != FATX_OK) {
                return status;
            }
            __builtin_memcpy(output, sector + start, bytes);
        }
        output += bytes;
        size -= bytes;
        offset += bytes;
        if (size != 0 && offset == cluster_bytes) {
            status = advance_chain(volume, &chain, sector);
            if (status != FATX_OK) {
                return status == FATX_END_OF_CHAIN ? FATX_CORRUPT : status;
            }
            offset = 0;
        }
    }
    *cursor = chain;
    if (!reaches_eof) {
        return FATX_OK;
    }
    status = advance_chain(volume, &chain, sector);
    if (status == FATX_END_OF_CHAIN) {
        return FATX_OK;
    }
    return status == FATX_OK ? FATX_CORRUPT : status;
}

int fatx_read(const struct fatx_file *file, uint32_t offset, void *buffer,
              uint32_t size)
{
    struct fatx_chain cursor = {0};
    return read_file(file, offset, buffer, size, &cursor);
}

/* ---- writing ------------------------------------------------------------
 * The same sources describe the write side: free FAT entries are 0, the
 * last cluster of a chain holds 0xFFFF (FATX16) or 0xFFFFFFFF (FATX32),
 * a deleted directory entry starts with 0xE5, and 0x00 or 0xFF in the
 * first byte ends a directory. Directory entries are 64 bytes: name
 * length, attributes, 42-byte name, first cluster, size, then three FAT
 * timestamps (creation, last write, last access). */

#define FATX_DELETED   0xE5u
#define FATX_SLOT_ENDS(b) ((b) == 0x00 || (b) == 0xFF)

int fatx_mount_rw(struct fatx_volume *volume, uint32_t sector_count,
                  fatx_read_sector_fn reader, fatx_write_sectors_fn writer,
                  void *context)
{
    int status = fatx_mount(volume, sector_count, reader, context);
    if (status == FATX_OK) {
        volume->write_sectors = writer;
        volume->free_hint = 1;
    }
    return status;
}

static void write_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static int put_sectors(const struct fatx_volume *volume, uint32_t lba,
                       uint32_t count, const void *buffer)
{
    if (!volume->write_sectors) {
        return FATX_READ_ONLY;
    }
    if (lba >= volume->sector_count || count > volume->sector_count - lba) {
        return FATX_CORRUPT;
    }
    return volume->write_sectors(volume->context, lba, count, buffer) == 0
        ? FATX_OK : FATX_IO;
}

static int put_sector(const struct fatx_volume *volume, uint32_t lba,
                      const void *buffer)
{
    return put_sectors(volume, lba, 1, buffer);
}

static uint32_t end_of_chain(const struct fatx_volume *volume)
{
    return volume->fat_entry_size == 2 ? 0xFFFFu : UINT32_MAX;
}

static uint32_t cluster_bytes(const struct fatx_volume *volume)
{
    return volume->sectors_per_cluster * FATX_SECTOR_SIZE;
}

static uint32_t fat_slot(const struct fatx_volume *volume, const uint8_t *p)
{
    return volume->fat_entry_size == 2 ?
           (uint32_t)p[0] | (uint32_t)p[1] << 8 : read_le32(p);
}

static void set_fat_slot(const struct fatx_volume *volume, uint8_t *p, uint32_t value)
{
    if (volume->fat_entry_size == 2) {
        p[0] = (uint8_t)value;
        p[1] = (uint8_t)(value >> 8);
    } else {
        write_le32(p, value);
    }
}

static int fat_get(const struct fatx_volume *volume, uint32_t cluster,
                   uint32_t *value)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    uint32_t byte = cluster * volume->fat_entry_size;
    int status = read_sector(volume, FATX_HEADER_SECTORS +
                             byte / FATX_SECTOR_SIZE, sector);
    if (status != FATX_OK) {
        return status;
    }
    const uint8_t *p = sector + byte % FATX_SECTOR_SIZE;
    *value = fat_slot(volume, p);
    return FATX_OK;
}

static int fat_set(const struct fatx_volume *volume, uint32_t cluster,
                   uint32_t value)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    uint32_t byte = cluster * volume->fat_entry_size;
    uint32_t lba = FATX_HEADER_SECTORS + byte / FATX_SECTOR_SIZE;
    int status = read_sector(volume, lba, sector);
    if (status != FATX_OK) {
        return status;
    }
    uint8_t *p = sector + byte % FATX_SECTOR_SIZE;
    set_fat_slot(volume, p, value);
    return put_sector(volume, lba, sector);
}

/* Next cluster in a chain, or 0 at the end. */
static int chain_next(const struct fatx_volume *volume, uint32_t cluster,
                      uint32_t *next)
{
    uint32_t value;
    int status = fat_get(volume, cluster, &value);
    if (status != FATX_OK) {
        return status;
    }
    if (value == end_of_chain(volume)) {
        *next = 0;
        return FATX_OK;
    }
    if (!valid_cluster(volume, value)) {
        return FATX_CORRUPT;
    }
    *next = value;
    return FATX_OK;
}

/* Commit a run of free entries in one FAT sector. When linking across
 * sectors, persist the new run before publishing its first cluster. */
static int alloc_extent(struct fatx_volume *volume, uint32_t prev, uint32_t want,
                        uint32_t *first, uint32_t *taken)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    uint32_t loaded = UINT32_MAX;
    uint32_t cluster = valid_cluster(volume, volume->free_hint) ? volume->free_hint : 1;
    const uint32_t width = volume->fat_entry_size, slots = FATX_SECTOR_SIZE / width;
    for (uint32_t n = 0; n < volume->cluster_count; n++) {
        uint32_t lba = FATX_HEADER_SECTORS + cluster / slots;
        if (lba != loaded) {
            int status = read_sector(volume, lba, sector);
            if (status != FATX_OK) {
                return status;
            }
            loaded = lba;
        }
        uint32_t count = 0;
        uint8_t *p = sector + (cluster % slots) * width;
        while (count < want && count < slots - cluster % slots &&
               count <= volume->cluster_count - cluster &&
               !fat_slot(volume, p + count * width)) {
            count++;
        }
        if (count) {
            for (uint32_t i = 0; i < count; i++) {
                set_fat_slot(volume, p + i * width, i + 1 == count ?
                             end_of_chain(volume) : cluster + i + 1);
            }
            bool same_sector = prev && prev / slots == cluster / slots;
            if (same_sector) {
                set_fat_slot(volume, sector + (prev % slots) * width, cluster);
            }
            int status = put_sector(volume, lba, sector);
            if (status == FATX_OK && prev && !same_sector) {
                status = fat_set(volume, prev, cluster);
                if (status != FATX_OK) {
                    __builtin_memset(p, 0, count * width);
                    if (put_sector(volume, lba, sector) != FATX_OK) {
                        volume->free_known = 0;
                    }
                }
            }
            if (status != FATX_OK) {
                return status;
            }
            volume->free_hint = cluster + count;
            if (volume->free_known) {
                volume->free_count -= count;
            }
            *first = cluster;
            *taken = count;
            return FATX_OK;
        }
        cluster = cluster == volume->cluster_count ? 1 : cluster + 1;
    }
    return FATX_FULL;
}

static int alloc_cluster(struct fatx_volume *volume, uint32_t prev, uint32_t *out)
{
    uint32_t taken;
    return alloc_extent(volume, prev, 1, out, &taken);
}

static int free_chain(struct fatx_volume *volume, uint32_t cluster)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    const uint32_t width = volume->fat_entry_size, slots = FATX_SECTOR_SIZE / width;
    while (cluster) {
        if (!valid_cluster(volume, cluster)) {
            return FATX_CORRUPT;
        }
        uint32_t group = cluster / slots, lba = FATX_HEADER_SECTORS + group;
        int status = read_sector(volume, lba, sector);
        if (status != FATX_OK) {
            return status;
        }
        uint32_t count = 0, lowest = cluster;
        do {
            uint8_t *p = sector + (cluster % slots) * width;
            uint32_t next = fat_slot(volume, p);
            if (next != end_of_chain(volume) && !valid_cluster(volume, next)) {
                return FATX_CORRUPT;
            }
            if (cluster < lowest) {
                lowest = cluster;
            }
            set_fat_slot(volume, p, 0);
            count++;
            cluster = next == end_of_chain(volume) ? 0 : next;
        } while (cluster && cluster / slots == group);
        status = put_sector(volume, lba, sector);
        if (status != FATX_OK) {
            return status;
        }
        if (volume->free_known) {
            volume->free_count += count;
        }
        if (lowest < volume->free_hint) {
            volume->free_hint = lowest;
        }
    }
    return FATX_OK;
}

static int fill_cluster(const struct fatx_volume *volume, uint32_t cluster,
                        uint8_t byte)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    for (uint32_t i = 0; i < sizeof sector; i++) {
        sector[i] = byte;
    }
    uint32_t lba = cluster_sector(volume, cluster);
    for (uint32_t s = 0; s < volume->sectors_per_cluster; s++) {
        int status = put_sector(volume, lba + s, sector);
        if (status != FATX_OK) {
            return status;
        }
    }
    return FATX_OK;
}

static void decode_entry(const uint8_t *raw, uint32_t lba, uint32_t offset,
                         struct fatx_entry *entry)
{
    entry->cursor = (struct fatx_chain){0};
    entry->attributes = raw[1];
    entry->cluster = read_le32(raw + 44);
    entry->size = read_le32(raw + 48);
    entry->times[0] = read_le32(raw + 52);
    entry->times[1] = read_le32(raw + 56);
    entry->times[2] = read_le32(raw + 60);
    entry->dirent_lba = lba;
    entry->dirent_offset = (uint16_t)offset;
}

/* Write the entry's cluster, size and last-write time back to its
 * directory entry. */
static int store_entry(const struct fatx_volume *volume,
                       const struct fatx_entry *entry)
{
    if (!entry->dirent_lba) {
        return FATX_OK;                 /* the root has no entry */
    }
    uint8_t sector[FATX_SECTOR_SIZE];
    int status = read_sector(volume, entry->dirent_lba, sector);
    if (status != FATX_OK) {
        return status;
    }
    uint8_t *raw = sector + entry->dirent_offset;
    /* Preallocated files often receive several writes within the same
     * two-second FAT timestamp. Compare the current on-disk slot: another
     * handle or a raw partition write may have changed it. */
    if (read_le32(raw + 44) == entry->cluster &&
        read_le32(raw + 48) == entry->size &&
        read_le32(raw + 52) == entry->times[0] &&
        read_le32(raw + 56) == entry->times[1] &&
        read_le32(raw + 60) == entry->times[2]) {
        return FATX_OK;
    }
    write_le32(raw + 44, entry->cluster);
    write_le32(raw + 48, entry->size);
    write_le32(raw + 52, entry->times[0]);
    write_le32(raw + 56, entry->times[1]);
    write_le32(raw + 60, entry->times[2]);
    return put_sector(volume, entry->dirent_lba, sector);
}

static void root_entry(const struct fatx_volume *volume,
                       struct fatx_entry *entry)
{
    *entry = (struct fatx_entry) {
        .cluster = volume->root_cluster,
        .attributes = FATX_ATTR_DIRECTORY,
    };
}

/* Visit directory slots in order. visit returns 1 to stop, 0 to go on,
 * or a negative status. Stops at the end-of-directory marker, passing it
 * to visit with raw[0] 0x00/0xFF. last_cluster gets the final cluster of
 * the directory chain when the chain runs out without a marker. */
typedef int (*slot_fn)(void *state, const uint8_t *raw, uint32_t lba,
                       uint32_t offset, uint32_t index);

static int walk_slots(const struct fatx_volume *volume, uint32_t cluster,
                      slot_fn visit, void *state, uint32_t *last_cluster)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    uint32_t index = 0;
    for (uint32_t n = 0; n < volume->cluster_count; n++) {
        if (!valid_cluster(volume, cluster)) {
            return FATX_CORRUPT;
        }
        uint32_t lba = cluster_sector(volume, cluster);
        for (uint32_t s = 0; s < volume->sectors_per_cluster; s++) {
            int status = read_sector(volume, lba + s, sector);
            if (status != FATX_OK) {
                return status;
            }
            for (uint32_t i = 0; i < sizeof sector; i += FATX_DIRENT_SIZE) {
                int result = visit(state, sector + i, lba + s, i, index++);
                if (result) {
                    return result;
                }
                if (FATX_SLOT_ENDS(sector[i])) {
                    return 0;
                }
            }
        }
        uint32_t next;
        int status = chain_next(volume, cluster, &next);
        if (status != FATX_OK) {
            return status;
        }
        if (!next) {
            if (last_cluster) {
                *last_cluster = cluster;
            }
            return 2;                   /* ran out of clusters, no marker */
        }
        cluster = next;
    }
    return FATX_CORRUPT;
}

struct find_state {
    const char *name;
    uint32_t length;
    struct fatx_entry *found;
    /* free slot for creation */
    uint32_t free_lba, free_offset;
    int have_free, free_is_end;
};

static int find_slot(void *opaque, const uint8_t *raw, uint32_t lba,
                     uint32_t offset, uint32_t index)
{
    (void)index;
    struct find_state *st = opaque;
    uint8_t length = raw[0];
    if (FATX_SLOT_ENDS(length) || length == FATX_DELETED) {
        if (!st->have_free) {
            st->have_free = 1;
            st->free_is_end = length != FATX_DELETED;
            st->free_lba = lba;
            st->free_offset = offset;
        }
        return 0;
    }
    if (length > FATX_MAX_NAME) {
        return FATX_CORRUPT;
    }
    if (st->name && length == st->length &&
        name_matches(raw + 2, st->name, length)) {
        decode_entry(raw, lba, offset, st->found);
        return 1;
    }
    return 0;
}

static int find_in(const struct fatx_volume *volume, uint32_t cluster,
                   const char *name, uint32_t length, struct fatx_entry *out)
{
    struct find_state st = {.name = name, .length = length, .found = out};
    int result = walk_slots(volume, cluster, find_slot, &st, NULL);
    if (result == 1) {
        return FATX_OK;
    }
    return result < 0 ? result : FATX_NOT_FOUND;
}

int fatx_lookup(const struct fatx_volume *volume, const char *path,
                uint32_t length, struct fatx_entry *entry)
{
    if (!volume || !entry || (!path && length)) {
        return FATX_INVALID;
    }
    struct fatx_entry current;
    root_entry(volume, &current);
    uint32_t i = 0;
    while (i < length && separator(path[i])) {
        i++;
    }
    while (i < length) {
        if (!(current.attributes & FATX_ATTR_DIRECTORY)) {
            return FATX_PATH_NOT_FOUND;
        }
        uint32_t start = i;
        while (i < length && !separator(path[i])) {
            i++;
        }
        uint32_t n = i - start;
        if (n > FATX_MAX_NAME) {
            return FATX_INVALID;
        }
        if ((n == 1 && path[start] == '.') ||
            (n == 2 && path[start] == '.' && path[start + 1] == '.')) {
            return FATX_INVALID;
        }
        while (i < length && separator(path[i])) {
            i++;
        }
        struct fatx_entry next;
        int status = current.cluster ? find_in(volume, current.cluster,
                                               path + start, n, &next) : FATX_NOT_FOUND;
        if (status == FATX_NOT_FOUND && i < length) {
            return FATX_PATH_NOT_FOUND;
        }
        if (status != FATX_OK) {
            return status;
        }
        current = next;
    }
    *entry = current;
    return FATX_OK;
}

static int valid_new_name(const char *name, uint32_t length)
{
    if (!name || length == 0 || length > FATX_MAX_NAME ||
        (length == 1 && name[0] == '.') ||
        (length == 2 && name[0] == '.' && name[1] == '.')) {
        return 0;
    }
    for (uint32_t i = 0; i < length; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (ch < 32 || ch >= 127 || ch == '\\' || ch == '/' || ch == ':' ||
            ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' ||
            ch == '|') {
            return 0;
        }
    }
    return 1;
}

int fatx_create(struct fatx_volume *volume, const struct fatx_entry *parent,
                const char *name, uint32_t length, int directory,
                uint32_t timestamp, struct fatx_entry *entry)
{
    if (!volume || !parent || !entry) {
        return FATX_INVALID;
    }
    if (!volume->write_sectors) {
        return FATX_READ_ONLY;
    }
    if (!(parent->attributes & FATX_ATTR_DIRECTORY) || !parent->cluster) {
        return FATX_NOT_DIRECTORY;
    }
    if (!valid_new_name(name, length)) {
        return FATX_INVALID;
    }

    struct find_state st = {.name = name, .length = length, .found = entry};
    uint32_t last = 0;
    int result = walk_slots(volume, parent->cluster, find_slot, &st, &last);
    if (result == 1) {
        return FATX_EXISTS;             /* entry holds the existing one */
    }
    if (result < 0) {
        return result;
    }

    /* A full directory grows by one cluster of end markers. */
    int status;
    if (!st.have_free) {
        uint32_t grown;
        status = alloc_cluster(volume, last, &grown);
        if (status != FATX_OK) {
            return status;
        }
        status = fill_cluster(volume, grown, 0xFF);
        if (status != FATX_OK) {
            return status;
        }
        st.have_free = 1;
        st.free_is_end = 1;
        st.free_lba = cluster_sector(volume, grown);
        st.free_offset = 0;
    }

    uint32_t first = 0;
    if (directory) {
        status = alloc_cluster(volume, 0, &first);
        if (status != FATX_OK) {
            return status;
        }
        status = fill_cluster(volume, first, 0xFF);
        if (status != FATX_OK) {
            free_chain(volume, first);
            return status;
        }
    }

    uint8_t sector[FATX_SECTOR_SIZE];
    status = read_sector(volume, st.free_lba, sector);
    if (status != FATX_OK) {
        return status;
    }
    uint8_t *raw = sector + st.free_offset;
    raw[0] = (uint8_t)length;
    raw[1] = directory ? FATX_ATTR_DIRECTORY : 0;
    for (uint32_t i = 0; i < FATX_MAX_NAME; i++) {
        raw[2 + i] = i < length ? (uint8_t)name[i] : 0xFF;
    }
    write_le32(raw + 44, first);
    write_le32(raw + 48, 0);
    write_le32(raw + 52, timestamp);
    write_le32(raw + 56, timestamp);
    write_le32(raw + 60, timestamp);
    /* Reusing the end marker: the next slot in this sector becomes the
     * marker. (A marker in a following sector or cluster is already there,
     * because new directory clusters are filled with 0xFF.) */
    if (st.free_is_end && st.free_offset + FATX_DIRENT_SIZE < sizeof sector) {
        raw[FATX_DIRENT_SIZE] = 0xFF;
    }
    if (st.free_is_end && st.free_offset + FATX_DIRENT_SIZE == sizeof sector) {
        uint32_t rel = st.free_lba - volume->first_data_sector;
        if ((rel + 1) % volume->sectors_per_cluster != 0) {
            uint8_t next[FATX_SECTOR_SIZE];
            status = read_sector(volume, st.free_lba + 1, next);
            if (status == FATX_OK && !FATX_SLOT_ENDS(next[0])) {
                next[0] = 0xFF;
                status = put_sector(volume, st.free_lba + 1, next);
            }
        }
    }
    if (status == FATX_OK) {
        status = put_sector(volume, st.free_lba, sector);
    }
    if (status != FATX_OK) {
        free_chain(volume, first);
        return status;
    }
    decode_entry(raw, st.free_lba, st.free_offset, entry);
    return FATX_OK;
}

int fatx_read_entry(const struct fatx_volume *volume,
                    struct fatx_entry *entry, uint32_t offset,
                    void *buffer, uint32_t size)
{
    if (!entry || (entry->attributes & FATX_ATTR_DIRECTORY)) {
        return FATX_IS_DIRECTORY;
    }
    struct fatx_file file = {volume, entry->cluster, entry->size};
    return read_file(&file, offset, buffer, size, &entry->cursor);
}

struct chain_growth {
    uint32_t previous_tail;
    uint32_t added;
};

/* Allocate the extension off-chain so a full disk leaves the old file intact. */
static int ensure_chain(struct fatx_volume *volume, struct fatx_entry *entry,
                        uint32_t bytes, struct chain_growth *growth)
{
    uint32_t cb = cluster_bytes(volume);
    uint32_t needed = bytes / cb + (bytes % cb != 0);
    /* The open file already verified the links up to its data cursor.
     * Truncation and raw partition writes invalidate that cursor. */
    uint32_t have = entry->cursor.steps;
    uint32_t last = 0;
    uint32_t cluster = entry->cursor.cluster ? entry->cursor.cluster : entry->cluster;
    int status;
    while (cluster) {
        last = cluster;
        if (++have > volume->cluster_count) {
            return FATX_CORRUPT;
        }
        status = chain_next(volume, cluster, &cluster);
        if (status != FATX_OK) {
            return status;
        }
    }
    uint32_t first = 0, tail = 0;
    while (have < needed) {
        uint32_t start, taken;
        status = alloc_extent(volume, tail, needed - have, &start, &taken);
        if (status != FATX_OK) {
            free_chain(volume, first);
            return status;
        }
        if (!first) {
            first = start;
        }
        tail = start + taken - 1;
        have += taken;
    }
    if (!first) {
        return FATX_OK;
    }
    if (last) {
        status = fat_set(volume, last, first);
        if (status != FATX_OK) {
            free_chain(volume, first);
            return status;
        }
    } else {
        entry->cluster = first;
    }
    *growth = (struct chain_growth){ .previous_tail = last, .added = first };
    return FATX_OK;
}

static void rollback_growth(struct fatx_volume *volume,
                            const struct chain_growth *growth)
{
    if (growth->added && (!growth->previous_tail ||
        fat_set(volume, growth->previous_tail, end_of_chain(volume)) == FATX_OK)) {
        free_chain(volume, growth->added);
    }
}

static int write_range(const struct fatx_volume *volume, uint32_t first,
                       uint32_t offset, const uint8_t *buffer, uint32_t size,
                       struct fatx_chain *cursor)
{
    static const uint8_t zeros[8 * FATX_SECTOR_SIZE];
    uint32_t cb = cluster_bytes(volume);
    uint8_t sector[FATX_SECTOR_SIZE];
    struct fatx_chain chain = cursor ? *cursor : (struct fatx_chain){0};
    int status = seek_chain(volume, first, offset / cb, &chain, sector);
    if (status != FATX_OK) {
        return status;
    }
    offset %= cb;
    while (size) {
        uint32_t lba = cluster_sector(volume, chain.cluster) + offset / FATX_SECTOR_SIZE;
        uint32_t start = offset % FATX_SECTOR_SIZE;
        uint32_t bytes;
        if (!start && size >= FATX_SECTOR_SIZE) {
            uint32_t span = size < cb - offset ? size : cb - offset;
            uint32_t cached_lba = UINT32_MAX;
            /* Extend a whole-sector write across verified adjacent clusters.
             * The next iteration seeks normally at a fragmented boundary. */
            bool fast_zeros = !buffer && volume->write_zeros;
            struct fatx_chain first_chain = chain;
            while ((buffer || fast_zeros) && size - span >= FATX_SECTOR_SIZE) {
                struct fatx_chain next = chain;
                status = advance_chain_cached(volume, &next, sector, &cached_lba);
                if (status != FATX_OK) {
                    return status == FATX_END_OF_CHAIN ? FATX_CORRUPT : status;
                }
                if (next.cluster != chain.cluster + 1) {
                    break;
                }
                chain = next;
                uint32_t remaining = size - span;
                span += remaining < cb ? remaining : cb;
            }
            uint32_t count;
            int zeroed = 1;
            if (fast_zeros) {
                count = span / FATX_SECTOR_SIZE;
                if (lba >= volume->sector_count || count > volume->sector_count - lba) {
                    return FATX_CORRUPT;
                }
                zeroed = volume->write_zeros(volume->context, lba, count);
                if (zeroed < 0) {
                    return FATX_IO;
                }
            }
            if (zeroed) {
                if (fast_zeros) {
                    /* Declined: write from the buffer within this cluster. */
                    chain = first_chain;
                    span = size < cb - offset ? size : cb - offset;
                }
                if (!buffer && span > sizeof(zeros)) {
                    span = sizeof(zeros);
                }
                count = span / FATX_SECTOR_SIZE;
                status = put_sectors(volume, lba, count, buffer ? buffer : zeros);
            }
            bytes = count * FATX_SECTOR_SIZE;
        } else {
            bytes = FATX_SECTOR_SIZE - start;
            if (bytes > size) {
                bytes = size;
            }
            if (bytes != FATX_SECTOR_SIZE) {
                status = read_sector(volume, lba, sector);
                if (status != FATX_OK) {
                    return status;
                }
            }
            for (uint32_t i = 0; i < bytes; i++) {
                sector[start + i] = buffer ? buffer[i] : 0;
            }
            status = put_sector(volume, lba, sector);
        }
        if (status != FATX_OK) {
            return status;
        }
        if (buffer) {
            buffer += bytes;
        }
        size -= bytes;
        /* Keep an exact end-of-cluster position until the next iteration. */
        offset = ((offset + bytes - 1) % cb) + 1;
        if (size && offset == cb) {
            status = advance_chain(volume, &chain, sector);
            if (status != FATX_OK) {
                return status == FATX_END_OF_CHAIN ? FATX_CORRUPT : status;
            }
            offset = 0;
        }
    }
    if (cursor) {
        *cursor = chain;
    }
    return FATX_OK;
}

int fatx_write(struct fatx_volume *volume, struct fatx_entry *entry,
               uint32_t offset, const void *buffer, uint32_t size,
               uint32_t timestamp)
{
    if (!volume || !entry || (!buffer && size)) {
        return FATX_INVALID;
    }
    if (!volume->write_sectors) {
        return FATX_READ_ONLY;
    }
    if (entry->attributes & FATX_ATTR_DIRECTORY) {
        return FATX_IS_DIRECTORY;
    }
    if (offset > UINT32_MAX - size) {
        return FATX_INVALID;
    }
    if (!size) {
        return FATX_OK;
    }
    struct fatx_entry updated = *entry;
    struct chain_growth growth = {0};
    uint32_t end = offset + size;
    int status = FATX_OK;
    if (end > entry->size) {
        status = ensure_chain(volume, &updated, end, &growth);
        if (status == FATX_OK && offset > entry->size) {
            status = write_range(volume, updated.cluster, entry->size, NULL,
                                 offset - entry->size, &updated.cursor);
        }
        updated.size = end;
    }
    if (status == FATX_OK) {
        status = write_range(volume, updated.cluster, offset, buffer, size,
                             &updated.cursor);
    }
    if (status == FATX_OK && (updated.size != entry->size ||
        updated.times[1] != timestamp || updated.times[2] != timestamp)) {
        updated.times[1] = updated.times[2] = timestamp;
        status = store_entry(volume, &updated);
    }
    if (status == FATX_OK) {
        *entry = updated;
    } else {
        rollback_growth(volume, &growth);
    }
    return status;
}

static int set_size(struct fatx_volume *volume, struct fatx_entry *entry,
                    uint32_t size, uint32_t timestamp, bool zero);

int fatx_set_size(struct fatx_volume *volume, struct fatx_entry *entry,
                  uint32_t size, uint32_t timestamp)
{
    return set_size(volume, entry, size, timestamp, true);
}

int fatx_set_size_lazy(struct fatx_volume *volume, struct fatx_entry *entry,
                       uint32_t size, uint32_t timestamp)
{
    return set_size(volume, entry, size, timestamp, false);
}

int fatx_zero_range(struct fatx_volume *volume, const struct fatx_entry *entry,
                    uint32_t offset, uint32_t length, void *scratch, uint32_t scratch_size)
{
    if (!volume || !entry || !volume->write_sectors) {
        return FATX_INVALID;
    }
    if (offset > entry->size || length > entry->size - offset) {
        return FATX_INVALID;
    }
    if (!length) {
        return FATX_OK;
    }
    if (!scratch || scratch_size < FATX_SECTOR_SIZE || volume->write_zeros) {
        return write_range(volume, entry->cluster, offset, NULL, length, NULL);
    }
    struct fatx_chain cursor = {0};
    if (scratch_size > length) {
        scratch_size = length;
    }
    __builtin_memset(scratch, 0, scratch_size);
    while (length) {
        uint32_t chunk = length < scratch_size ? length : scratch_size;
        int status = write_range(volume, entry->cluster, offset, scratch, chunk, &cursor);
        if (status != FATX_OK) {
            return status;
        }
        offset += chunk;
        length -= chunk;
    }
    return FATX_OK;
}

static int set_size(struct fatx_volume *volume, struct fatx_entry *entry,
                    uint32_t size, uint32_t timestamp, bool zero)
{
    if (!volume || !entry) {
        return FATX_INVALID;
    }
    if (!volume->write_sectors) {
        return FATX_READ_ONLY;
    }
    if (entry->attributes & FATX_ATTR_DIRECTORY) {
        return FATX_IS_DIRECTORY;
    }
    struct fatx_entry updated = *entry;
    struct chain_growth growth = {0};
    uint32_t tail = 0, detached = 0;
    int status = FATX_OK;
    if (size > entry->size) {
        /* Refuse at once what cannot fit, instead of allocating cluster
         * by cluster until the volume runs out. */
        uint32_t cb = cluster_bytes(volume);
        uint32_t have = entry->size / cb + (entry->size % cb != 0);
        uint32_t want = size / cb + (size % cb != 0);
        uint32_t free;
        if (want > have && fatx_free_clusters(volume, &free) == FATX_OK &&
            free < want - have) {
            return FATX_FULL;
        }
        status = ensure_chain(volume, &updated, size, &growth);
        if (status == FATX_OK && zero) {
            status = write_range(volume, updated.cluster, entry->size, NULL,
                                 size - entry->size, &updated.cursor);
        }
    } else if (!size) {
        detached = updated.cluster;
        updated.cluster = 0;
    } else if (size < entry->size) {
        uint32_t cb = cluster_bytes(volume);
        uint32_t keep = size / cb + (size % cb != 0);
        /* Cache each FAT sector while walking the retained chain. */
        struct fatx_chain chain = {0};
        uint8_t sector[FATX_SECTOR_SIZE];
        status = seek_chain(volume, entry->cluster, keep - 1, &chain, sector);
        if (status != FATX_OK) {
            return status;
        }
        tail = chain.cluster;
        status = chain_next(volume, tail, &detached);
        if (status == FATX_OK && detached) {
            status = fat_set(volume, tail, end_of_chain(volume));
        }
    }
    if (status != FATX_OK) {
        rollback_growth(volume, &growth);
        return status;
    }
    if (size < entry->size) {
        updated.cursor = (struct fatx_chain){0};
    }
    updated.size = size;
    updated.times[1] = updated.times[2] = timestamp;
    status = store_entry(volume, &updated);
    if (status != FATX_OK) {
        rollback_growth(volume, &growth);
        if (tail && detached) {
            fat_set(volume, tail, detached);
        }
        return status;
    }
    *entry = updated;
    /* The new entry is committed. Detached clusters may now be reclaimed. */
    free_chain(volume, detached);
    return FATX_OK;
}

static int any_slot(void *state, const uint8_t *raw, uint32_t lba,
                    uint32_t offset, uint32_t index)
{
    (void)lba; (void)offset; (void)index;
    if (FATX_SLOT_ENDS(raw[0]) || raw[0] == FATX_DELETED) {
        return 0;
    }
    *(int *)state = 1;
    return 1;
}

static void rename_slot(uint8_t *raw, const char *name, uint32_t length)
{
    raw[0] = (uint8_t)length;
    for (uint32_t i = 0; i < FATX_MAX_NAME; i++) {
        raw[2 + i] = i < length ? (uint8_t)name[i] : 0xff;
    }
}

int fatx_move_file(struct fatx_volume *volume, struct fatx_entry *entry,
                   const struct fatx_entry *parent, const char *name,
                   uint32_t length, int replace)
{
    if (!volume || !entry || !entry->dirent_lba || !parent ||
        !valid_new_name(name, length)) {
        return FATX_INVALID;
    }
    if (!volume->write_sectors) {
        return FATX_READ_ONLY;
    }
    if (entry->attributes & FATX_ATTR_DIRECTORY) {
        return FATX_IS_DIRECTORY;
    }
    if (!(parent->attributes & FATX_ATTR_DIRECTORY) || !parent->cluster) {
        return FATX_NOT_DIRECTORY;
    }

    struct fatx_entry target;
    bool created = false;
    int status = find_in(volume, parent->cluster, name, length, &target);
    if (status == FATX_OK && target.dirent_lba == entry->dirent_lba &&
        target.dirent_offset == entry->dirent_offset) {
        uint8_t sector[FATX_SECTOR_SIZE];
        status = read_sector(volume, entry->dirent_lba, sector);
        if (status == FATX_OK) {
            rename_slot(sector + entry->dirent_offset, name, length);
            status = put_sector(volume, entry->dirent_lba, sector);
        }
        return status;
    }
    if (status == FATX_OK) {
        if (!replace) {
            return FATX_EXISTS;
        }
        if (target.attributes & FATX_ATTR_DIRECTORY) {
            return FATX_IS_DIRECTORY;
        }
        if (target.attributes & FATX_ATTR_READ_ONLY) {
            return FATX_READ_ONLY;
        }
    } else if (status == FATX_NOT_FOUND) {
        status = fatx_create(volume, parent, name, length, 0, entry->times[0], &target);
        created = status == FATX_OK;
    }
    if (status != FATX_OK) {
        return status;
    }

    uint8_t source_sector[FATX_SECTOR_SIZE], target_sector[FATX_SECTOR_SIZE];
    status = read_sector(volume, entry->dirent_lba, source_sector);
    if (status != FATX_OK) {
        if (created) {
            fatx_delete(volume, &target);
        }
        return status;
    }
    bool same_sector = entry->dirent_lba == target.dirent_lba;
    uint8_t *destination = same_sector ? source_sector : target_sector;
    if (!same_sector) {
        status = read_sector(volume, target.dirent_lba, target_sector);
        if (status != FATX_OK) {
            if (created) {
                fatx_delete(volume, &target);
            }
            return status;
        }
    }
    uint8_t *source_slot = source_sector + entry->dirent_offset;
    uint8_t *target_slot = destination + target.dirent_offset;
    uint8_t previous[FATX_DIRENT_SIZE];
    for (unsigned i = 0; i < FATX_DIRENT_SIZE; i++) {
        previous[i] = target_slot[i];
        target_slot[i] = source_slot[i];
    }
    rename_slot(target_slot, name, length);
    source_slot[0] = FATX_DELETED;
    status = put_sector(volume, target.dirent_lba, destination);
    if (status == FATX_OK && !same_sector) {
        status = put_sector(volume, entry->dirent_lba, source_sector);
        if (status != FATX_OK) {
            for (unsigned i = 0; i < FATX_DIRENT_SIZE; i++) {
                target_slot[i] = previous[i];
            }
            put_sector(volume, target.dirent_lba, destination);
        }
    }
    if (status == FATX_OK) {
        entry->dirent_lba = target.dirent_lba;
        entry->dirent_offset = target.dirent_offset;
        if (target.cluster && target.cluster != entry->cluster) {
            free_chain(volume, target.cluster);
        }
    }
    if (status != FATX_OK && created) {
        fatx_delete(volume, &target);
    }
    return status;
}

int fatx_rename(struct fatx_volume *volume, const struct fatx_entry *parent,
                const struct fatx_entry *entry, const char *name,
                uint32_t length)
{
    if (!volume || !parent || !entry || !entry->dirent_lba ||
        !valid_new_name(name, length)) {
        return FATX_INVALID;
    }
    if (!volume->write_sectors) {
        return FATX_READ_ONLY;
    }
    if (!(parent->attributes & FATX_ATTR_DIRECTORY) || !parent->cluster) {
        return FATX_NOT_DIRECTORY;
    }
    struct fatx_entry existing;
    int status = find_in(volume, parent->cluster, name, length, &existing);
    if (status == FATX_OK && (existing.dirent_lba != entry->dirent_lba ||
                              existing.dirent_offset != entry->dirent_offset)) {
        return FATX_EXISTS;
    }
    if (status != FATX_OK && status != FATX_NOT_FOUND) {
        return status;
    }
    uint8_t sector[FATX_SECTOR_SIZE];
    status = read_sector(volume, entry->dirent_lba, sector);
    if (status == FATX_OK) {
        rename_slot(sector + entry->dirent_offset, name, length);
        status = put_sector(volume, entry->dirent_lba, sector);
    }
    return status;
}

int fatx_delete(struct fatx_volume *volume, const struct fatx_entry *entry)
{
    if (!volume || !entry || !entry->dirent_lba) {
        return FATX_INVALID;
    }
    if (!volume->write_sectors) {
        return FATX_READ_ONLY;
    }
    if ((entry->attributes & FATX_ATTR_DIRECTORY) && entry->cluster) {
        int used = 0;
        int result = walk_slots(volume, entry->cluster, any_slot, &used, NULL);
        if (result < 0) {
            return result;
        }
        if (used) {
            return FATX_NOT_EMPTY;
        }
    }
    uint8_t sector[FATX_SECTOR_SIZE];
    int status = read_sector(volume, entry->dirent_lba, sector);
    if (status != FATX_OK) {
        return status;
    }
    sector[entry->dirent_offset] = FATX_DELETED;
    status = put_sector(volume, entry->dirent_lba, sector);
    if (status == FATX_OK && entry->cluster) {
        status = free_chain(volume, entry->cluster);
    }
    return status;
}

struct next_state {
    uint32_t from;
    char *name;
    uint32_t *length;
    struct fatx_entry *entry;
    uint32_t index;
};

static int next_slot(void *opaque, const uint8_t *raw, uint32_t lba,
                     uint32_t offset, uint32_t index)
{
    struct next_state *st = opaque;
    if (index < st->from || FATX_SLOT_ENDS(raw[0]) || raw[0] == FATX_DELETED) {
        return 0;
    }
    if (raw[0] > FATX_MAX_NAME) {
        return FATX_CORRUPT;
    }
    *st->length = raw[0];
    for (uint32_t i = 0; i < raw[0]; i++) {
        st->name[i] = (char)raw[2 + i];
    }
    decode_entry(raw, lba, offset, st->entry);
    st->index = index;
    return 1;
}

int fatx_next_entry(const struct fatx_volume *volume,
                    const struct fatx_entry *directory, uint32_t *index,
                    char name[FATX_NAME_MAX], uint32_t *length,
                    struct fatx_entry *entry)
{
    if (!volume || !directory || !index || !name || !length || !entry) {
        return FATX_INVALID;
    }
    if (!(directory->attributes & FATX_ATTR_DIRECTORY)) {
        return FATX_NOT_DIRECTORY;
    }
    if (!directory->cluster) {
        return FATX_NOT_FOUND;
    }
    struct next_state st = {*index, name, length, entry, 0};
    int result = walk_slots(volume, directory->cluster, next_slot, &st, NULL);
    if (result == 1) {
        *index = st.index + 1;
        return FATX_OK;
    }
    return result < 0 ? result : FATX_NOT_FOUND;
}

int fatx_free_clusters_buffered(struct fatx_volume *volume, uint32_t *count,
                                uint8_t *buffer, uint32_t buffer_sectors)
{
    if (!volume || !count || !buffer || !buffer_sectors || !volume->read_sector ||
        (volume->fat_entry_size != 2 && volume->fat_entry_size != 4)) {
        return FATX_INVALID;
    }
    if (!volume->free_known) {
        uint32_t free = 0;
        uint32_t slots = FATX_SECTOR_SIZE / volume->fat_entry_size;
        uint32_t sectors = volume->cluster_count / slots + 1;
        if (!volume->read_sectors) {
            buffer_sectors = 1;
        }
        for (uint32_t first = 0; first < sectors;) {
            uint32_t n = sectors - first;
            if (n > buffer_sectors) {
                n = buffer_sectors;
            }
            uint32_t lba = FATX_HEADER_SECTORS + first;
            if (lba >= volume->first_data_sector || n > volume->first_data_sector - lba) {
                return FATX_CORRUPT;
            }
            if (n == 1) {
                int status = read_sector(volume, lba, buffer);
                if (status != FATX_OK) {
                    return status;
                }
            } else if (volume->read_sectors(volume->context, lba, n, buffer)) {
                return FATX_IO;
            }
            /* Slot zero is reserved. Padding after the last addressable
             * cluster can contain zeros or data and is not free space. */
            uint32_t entries = volume->cluster_count + 1 - first * slots;
            if (entries > n * slots) {
                entries = n * slots;
            }
            for (uint32_t i = first == 0; i < entries; i++) {
                free += !fat_slot(volume, buffer + i * volume->fat_entry_size);
            }
            first += n;
        }
        volume->free_count = free;
        volume->free_known = 1;
    }
    *count = volume->free_count;
    return FATX_OK;
}

int fatx_free_clusters(struct fatx_volume *volume, uint32_t *count)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    return fatx_free_clusters_buffered(volume, count, sector, 1);
}
