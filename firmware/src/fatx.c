/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Read-only FATX. On-disk fields and directory layout are described by
 * XboxDevWiki (https://xboxdevwiki.net/FATX) and Aerosoul's measurements
 * (https://aerosoul94.github.io/blog/2020/02/25/fatx-reading-and-recovery.html).
 * FAT geometry: https://free60.org/System-Software/Systems/FATX/
 */
#include <stddef.h>
#include <stdint.h>

#include "fatx.h"

#define FATX_HEADER_SECTORS 8u
#define FATX_FAT16_LIMIT    0xFFF0u
#define FATX_MAX_CLUSTERS   0x10000000u
#define FATX_DIRENT_SIZE    64u
#define FATX_MAX_NAME       42u
#define FATX_DIRECTORY      0x10u
#define FATX_END_OF_CHAIN   1

struct fatx_chain {
    uint32_t cluster;
    uint32_t checkpoint;
    uint32_t steps;
};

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

    /* FAT[0] is reserved. The aligned chainmap is sized from the entire
     * partition. Actual data clusters exclude the header and chainmap. */
    uint32_t fat_entries = sector_count / sectors_per_cluster + 1;
    uint32_t entry_size = fat_entries < FATX_FAT16_LIMIT ? 2 : 4;
    uint32_t fat_pages = (fat_entries * entry_size + 4095) / 4096;
    uint32_t first_data_sector = FATX_HEADER_SECTORS * (1 + fat_pages);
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

static int advance_chain(const struct fatx_volume *volume,
                         struct fatx_chain *chain, uint8_t *sector)
{
    uint32_t entry = chain->cluster * volume->fat_entry_size;
    int status = read_sector(volume, FATX_HEADER_SECTORS +
                            entry / FATX_SECTOR_SIZE, sector);
    if (status != FATX_OK) {
        return status;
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

static int transfer(const struct fatx_file *file, uint32_t offset, void *output,
                    const void *input, uint32_t size, fatx_write_sector_fn writer,
                    uint32_t *written)
{
    if (!file || !file->volume || !file->volume->read_sector ||
        offset > file->size ||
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
    struct fatx_chain chain = {
        .cluster = file->first_cluster,
        .checkpoint = file->first_cluster,
    };
    uint32_t cluster_bytes = volume->sectors_per_cluster * FATX_SECTOR_SIZE;
    uint8_t sector[FATX_SECTOR_SIZE];
    for (; offset >= cluster_bytes; offset -= cluster_bytes) {
        int status = advance_chain(volume, &chain, sector);
        if (status != FATX_OK) {
            return status == FATX_END_OF_CHAIN ? FATX_CORRUPT : status;
        }
    }

    uint8_t *destination = output;
    const uint8_t *source = input;
    while (size != 0) {
        uint32_t lba = cluster_sector(volume, chain.cluster) +
                       offset / FATX_SECTOR_SIZE;
        uint32_t start = offset % FATX_SECTOR_SIZE;
        uint32_t bytes = FATX_SECTOR_SIZE - start;
        if (bytes > size) {
            bytes = size;
        }
        int status = FATX_OK;
        if (destination || writer) {
            status = read_sector(volume, lba, sector);
            if (status != FATX_OK) {
                return status;
            }
        }
        if (writer) {
            for (uint32_t i = 0; i < bytes; i++) {
                sector[start + i] = source[i];
            }
            if (writer(volume->context, lba, sector) != 0) {
                return FATX_IO;
            }
            source += bytes;
            *written += bytes;
        } else if (destination) {
            for (uint32_t i = 0; i < bytes; i++) {
                destination[i] = sector[start + i];
            }
            destination += bytes;
        }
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
    if (!reaches_eof) {
        return FATX_OK;
    }
    int status = advance_chain(volume, &chain, sector);
    if (status == FATX_END_OF_CHAIN) {
        return FATX_OK;
    }
    return status == FATX_OK ? FATX_CORRUPT : status;
}


int fatx_read(const struct fatx_file *file, uint32_t offset, void *buffer, uint32_t size)
{
    return !buffer && size ? FATX_INVALID :
           transfer(file, offset, buffer, 0, size, 0, 0);
}

int fatx_overwrite(const struct fatx_file *file, uint32_t offset, const void *data,
                   uint32_t size, fatx_write_sector_fn writer, uint32_t *written)
{
    if (!writer || !written || (!data && size)) {
        return FATX_INVALID;
    }
    *written = 0;
    /* Check the chain before changing any sector. */
    int status = transfer(file, offset, 0, 0, size, 0, 0);
    return status == FATX_OK ?
           transfer(file, offset, 0, data, size, writer, written) : status;
}
