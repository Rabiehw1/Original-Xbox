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

int fatx_count_free(const struct fatx_volume *volume, uint32_t *free_clusters)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    uint32_t free = 0;
    uint32_t entries_per_sector = sizeof(sector) / volume->fat_entry_size;
    for (uint32_t cluster = 1; cluster <= volume->cluster_count;) {
        int status = read_sector(volume, FATX_HEADER_SECTORS +
                                 cluster / entries_per_sector, sector);
        if (status != FATX_OK) {
            return status;
        }
        unsigned index = cluster % entries_per_sector;
        while (index < entries_per_sector && cluster <= volume->cluster_count) {
            const uint8_t *entry = sector + index * volume->fat_entry_size;
            uint32_t value = volume->fat_entry_size == 2 ?
                             (uint32_t)entry[0] | (uint32_t)entry[1] << 8 :
                             read_le32(entry);
            if (value == 0 && cluster != volume->root_cluster) {
                free++;
            }
            index++;
            cluster++;
        }
    }
    *free_clusters = free;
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

struct directory_slot {
    uint32_t sector, offset;
    int available;
};

static int lookup_dir(const struct fatx_volume *volume, uint32_t cluster,
                      const char *name, uint32_t size,
                      struct fatx_dirent *found, struct directory_slot *slot)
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
                if (slot && !slot->available &&
                    (length == 0 || length == 0xff || length == 0xe5)) {
                    *slot = (struct directory_slot){lba + s, i, 1};
                }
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
                    if (slot) {
                        *slot = (struct directory_slot){lba + s, i, 1};
                    }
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

static void store_le(uint8_t *bytes, uint32_t value, unsigned length)
{
    for (unsigned i = 0; i < length; i++) {
        bytes[i] = value >> (8 * i);
    }
}

static int allocate_cluster(const struct fatx_volume *v, fatx_write_sector_fn write,
                            uint8_t fill, uint32_t *created)
{
    uint8_t fat[FATX_SECTOR_SIZE], empty[FATX_SECTOR_SIZE];
    uint32_t fat_sector = UINT32_MAX;
    for (uint32_t cluster = 1; cluster <= v->cluster_count; cluster++) {
        uint32_t index = cluster * v->fat_entry_size;
        uint32_t sector = FATX_HEADER_SECTORS + index / FATX_SECTOR_SIZE;
        if (sector != fat_sector) {
            if (read_sector(v, sector, fat) != FATX_OK) {
                return FATX_IO;
            }
            fat_sector = sector;
        }
        uint8_t *item = fat + index % FATX_SECTOR_SIZE;
        int occupied = cluster == v->root_cluster;
        for (unsigned i = 0; i < v->fat_entry_size; i++) {
            occupied |= item[i];
        }
        if (occupied) {
            continue;
        }

        for (unsigned i = 0; i < sizeof(empty); i++) {
            empty[i] = fill;
        }
        uint32_t lba = cluster_sector(v, cluster);
        for (unsigned i = 0; i < v->sectors_per_cluster; i++) {
            if (write(v->context, lba + i, empty)) {
                return FATX_IO;
            }
        }
        store_le(item, UINT32_MAX, v->fat_entry_size);
        if (write(v->context, sector, fat)) {
            return FATX_IO;
        }

        *created = cluster;
        return FATX_OK;
    }
    return FATX_NO_SPACE;
}

static int create_entry(const struct fatx_volume *v, const char *name,
                        uint32_t length, const struct directory_slot *slot,
                        fatx_write_sector_fn write, int directory, uint32_t *created)
{
    if (!slot->available) {
        return FATX_NO_SPACE;
    }
    uint8_t parent[FATX_SECTOR_SIZE];
    if (read_sector(v, slot->sector, parent) != FATX_OK) {
        return FATX_IO;
    }
    uint32_t cluster = 0;
    if (directory) {
        int status = allocate_cluster(v, write, 0xff, &cluster);
        if (status != FATX_OK) {
            return status;
        }
    }
    uint8_t *entry = parent + slot->offset;
    for (unsigned i = 0; i < FATX_DIRENT_SIZE; i++) {
        entry[i] = 0;
    }
    entry[0] = length;
    entry[1] = directory ? FATX_DIRECTORY : 0x20;
    for (unsigned i = 0; i < length; i++) {
        entry[i + 2] = name[i];
    }
    store_le(entry + 44, cluster, 4);
    if (write(v->context, slot->sector, parent)) {
        return FATX_IO;
    }
    *created = cluster;
    return 1;
}

static int open_path(const struct fatx_volume *v, uint32_t start,
                        const char *path, uint32_t length,
                        fatx_write_sector_fn writer, uint32_t *cluster, struct fatx_save *save)
{
    uint32_t directory = start ? start : v->root_cluster;
    while (length) {
        if (separator(*path)) {
            path++;
            length--;
            continue;
        }
        unsigned component = 0;
        while (component < length && !separator(path[component])) {
            unsigned char ch = path[component];
            if (component == FATX_MAX_NAME || ch < 32 || ch == ':' || ch == '*' ||
                ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
                return FATX_INVALID;
            }
            component++;
        }
        if ((component == 1 && path[0] == '.') ||
            (component == 2 && path[0] == '.' && path[1] == '.')) {
            return FATX_INVALID;
        }
        unsigned next = component;
        while (next < length && separator(path[next])) {
            next++;
        }

        struct fatx_dirent entry;
        struct directory_slot slot = {0};
        int status = lookup_dir(v, directory, path, component, &entry, &slot);
        if (save && next == length && component != next) {
            return FATX_NOT_DIRECTORY;
        }
        if (status == FATX_NOT_FOUND && writer && next == length) {
            status = create_entry(v, path, component, &slot, writer, !save, cluster);
        }
        if (save && next == length && status >= FATX_OK) {
            if (status == FATX_OK && (entry.attributes & FATX_DIRECTORY)) {
                return FATX_IS_DIRECTORY;
            }
            *save = (struct fatx_save){slot.sector, slot.offset};
            return status;
        }
        if (status != FATX_OK) {
            return status;
        }
        if (!(entry.attributes & FATX_DIRECTORY)) {
            return FATX_NOT_DIRECTORY;
        }
        if (!valid_cluster(v, entry.cluster)) {
            return FATX_CORRUPT;
        }
        directory = entry.cluster;
        path += next;
        length -= next;
    }
    if (save) {
        return FATX_IS_DIRECTORY;
    }
    *cluster = directory;
    return FATX_OK;
}

int fatx_open_directory(const struct fatx_volume *v, uint32_t start,
                        const char *path, uint32_t length,
                        fatx_write_sector_fn writer, uint32_t *cluster)
{
    return open_path(v, start, path, length, writer, cluster, NULL);
}

int fatx_open_save(const struct fatx_volume *v, uint32_t start,
                   const char *path, uint32_t length,
                   fatx_write_sector_fn writer, struct fatx_save *save)
{
    uint32_t unused;
    return open_path(v, start, path, length, writer, &unused, save);
}

int fatx_load_save(const struct fatx_volume *v, const struct fatx_save *save,
                   struct fatx_file *file)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    if (read_sector(v, save->sector, sector) != FATX_OK) {
        return FATX_IO;
    }
    const uint8_t *entry = sector + save->offset;
    uint32_t first = read_le32(entry + 44), size = read_le32(entry + 48);
    if ((first || size) && !valid_cluster(v, first)) {
        return FATX_CORRUPT;
    }
    *file = (struct fatx_file){v, first, size};
    return FATX_OK;
}

static int link_cluster(const struct fatx_volume *v, uint32_t from, uint32_t to,
                        fatx_write_sector_fn writer)
{
    uint8_t sector[FATX_SECTOR_SIZE];
    uint32_t index = from * v->fat_entry_size;
    uint32_t lba = FATX_HEADER_SECTORS + index / FATX_SECTOR_SIZE;
    if (read_sector(v, lba, sector) != FATX_OK) {
        return FATX_IO;
    }
    store_le(sector + index % FATX_SECTOR_SIZE, to, v->fat_entry_size);
    return writer(v->context, lba, sector) ? FATX_IO : FATX_OK;
}

int fatx_write_save(const struct fatx_volume *v, const struct fatx_save *save,
                    uint32_t offset, const void *data, uint32_t length,
                    fatx_write_sector_fn writer)
{
    struct fatx_file file;
    int status = fatx_load_save(v, save, &file);
    if (status != FATX_OK || !length) {
        return status;
    }
    if (offset > file.size || length > UINT32_MAX - offset) {
        return FATX_INVALID;
    }
    uint32_t end = offset + length;
    uint8_t sector[FATX_SECTOR_SIZE];
    uint32_t first = file.first_cluster;
    if (!first) {
        status = allocate_cluster(v, writer, 0, &first);
        if (status != FATX_OK) {
            return status;
        }
        /* Publish the reservation with EOF still zero, so a partial
         * write can retry using the same chain. */
        if (read_sector(v, save->sector, sector) != FATX_OK) {
            return FATX_IO;
        }
        store_le(sector + save->offset + 44, first, 4);
        if (writer(v->context, save->sector, sector)) {
            return FATX_IO;
        }
    }

    const uint8_t *input = data;
    uint32_t cluster_bytes = v->sectors_per_cluster * FATX_SECTOR_SIZE;
    struct fatx_chain chain = {.cluster = first, .checkpoint = first};
    for (uint32_t base = 0;;) {
        if (offset - base < cluster_bytes) {
            uint32_t within = offset - base;
            while (within < cluster_bytes && offset < end) {
                unsigned skip = within % FATX_SECTOR_SIZE;
                uint32_t lba = cluster_sector(v, chain.cluster) + within / FATX_SECTOR_SIZE;
                uint32_t count = FATX_SECTOR_SIZE - skip;
                if (count > end - offset) {
                    count = end - offset;
                }
                if (count != FATX_SECTOR_SIZE && read_sector(v, lba, sector) != FATX_OK) {
                    return FATX_IO;
                }
                for (unsigned i = 0; i < count; i++) {
                    sector[skip + i] = *input++;
                }
                if (writer(v->context, lba, sector)) {
                    return FATX_IO;
                }
                offset += count;
                within += count;
            }
        }
        if (offset == end) {
            break;
        }
        base += cluster_bytes;
        uint32_t previous = chain.cluster;
        status = advance_chain(v, &chain, sector);
        if (status == FATX_END_OF_CHAIN && base >= file.size) {
            uint32_t next;
            status = allocate_cluster(v, writer, 0, &next);
            if (status == FATX_OK) {
                status = link_cluster(v, previous, next, writer);
                chain.cluster = next;
            }
        }
        if (status != FATX_OK) {
            return status == FATX_END_OF_CHAIN ? FATX_CORRUPT : status;
        }
    }
    if (end <= file.size) {
        return FATX_OK;
    }
    if (read_sector(v, save->sector, sector) != FATX_OK) {
        return FATX_IO;
    }
    store_le(sector + save->offset + 44, first, 4);
    store_le(sector + save->offset + 48, end, 4);
    return writer(v->context, save->sector, sector) ? FATX_IO : FATX_OK;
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
        int status = lookup_dir(volume, directory, path, length, &entry, NULL);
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

int fatx_read(const struct fatx_file *file, uint32_t offset, void *buffer,
              uint32_t size)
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

    uint8_t *output = buffer;
    while (size != 0) {
        uint32_t lba = cluster_sector(volume, chain.cluster) +
                       offset / FATX_SECTOR_SIZE;
        uint32_t start = offset % FATX_SECTOR_SIZE;
        uint32_t bytes = FATX_SECTOR_SIZE - start;
        if (bytes > size) {
            bytes = size;
        }
        int status = read_sector(volume, lba, sector);
        if (status != FATX_OK) {
            return status;
        }
        for (uint32_t i = 0; i < bytes; i++) {
            output[i] = sector[start + i];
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
    if (!reaches_eof) {
        return FATX_OK;
    }
    int status = advance_chain(volume, &chain, sector);
    if (status == FATX_END_OF_CHAIN) {
        return FATX_OK;
    }
    return status == FATX_OK ? FATX_CORRUPT : status;
}
