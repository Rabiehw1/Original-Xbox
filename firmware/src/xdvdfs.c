/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Standalone Xbox game partition layout documented at xboxdevwiki.net/XDVDFS. */
#include "xdvdfs.h"
#include "ata.h"
#include <stdbool.h>

#define VOLUME_LBA 32u
#define DIRECTORY_ENTRY_SIZE 14u
#define ATTR_DIRECTORY 0x10u

static const char magic[] = "MICROSOFT*XBOX*MEDIA";

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool matches_magic(const uint8_t *data)
{
    for (unsigned i = 0; i < sizeof(magic) - 1; i++) {
        if (data[i] != magic[i]) {
            return false;
        }
    }
    return true;
}

static bool extent_fits(uint32_t blocks, uint32_t lba, uint32_t bytes)
{
    return bytes && lba < blocks &&
           (bytes - 1) / ATAPI_BLOCK_SIZE < blocks - lba;
}

/* Directory headers and names share sectors. Keep the last sector
 * for this lookup only, including across levels of the path. */
struct sector_scratch {
    uint8_t data[ATAPI_BLOCK_SIZE];
    uint32_t block;
    bool valid;
};

static enum xbe_read_result read_extent(const struct xdvdfs_file *file,
                                        uint32_t offset, uint8_t *out,
                                        uint32_t size, struct sector_scratch *scratch)
{
    if (offset > file->size || size > file->size - offset) {
        return XBE_READ_CORRUPT;
    }
    while (size) {
        uint32_t block = file->volume_start + file->lba + offset / ATAPI_BLOCK_SIZE;
        uint32_t skip = offset % ATAPI_BLOCK_SIZE;
        uint32_t available = ATAPI_BLOCK_SIZE - skip;
        uint32_t chunk = size < available ? size : available;
        if (!skip && size >= 2 * ATAPI_BLOCK_SIZE) {
            /* Whole blocks in one request. */
            uint32_t blocks = size / ATAPI_BLOCK_SIZE;
            if (atapi_read_blocks(block, blocks, out) != ATA_OK) {
                return XBE_READ_IO;
            }
            chunk = blocks * ATAPI_BLOCK_SIZE;
        } else if (!skip && chunk == ATAPI_BLOCK_SIZE) {
            if (atapi_read_block(block, out) != ATA_OK) {
                return XBE_READ_IO;
            }
        } else {
            if (!scratch->valid || scratch->block != block) {
                if (atapi_read_block(block, scratch->data) != ATA_OK) {
                    return XBE_READ_IO;
                }
                scratch->block = block;
                scratch->valid = true;
            }
            __builtin_memcpy(out, scratch->data + skip, chunk);
        }
        offset += chunk;
        out += chunk;
        size -= chunk;
    }
    return XBE_READ_OK;
}

enum xbe_read_result xdvdfs_read(const void *context, uint32_t offset,
                                void *buffer, uint32_t size)
{
    struct sector_scratch scratch;
    scratch.valid = false;
    return read_extent(context, offset, buffer, size, &scratch);
}

static unsigned fold(unsigned ch)
{
    return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch;
}

static int compare_name(const char *key, unsigned key_size,
                        const uint8_t *name, unsigned length)
{
    for (unsigned i = 0; i < key_size && i < length; i++) {
        int diff = (int)fold((uint8_t)key[i]) - (int)fold(name[i]);
        if (diff) {
            return diff;
        }
    }
    return (int)key_size - (int)length;
}

static enum xdvdfs_result read_entry(uint32_t blocks, const struct xdvdfs_file *root,
                                    uint16_t index, struct xdvdfs_entry *entry,
                                    struct sector_scratch *scratch)
{
    uint8_t header[DIRECTORY_ENTRY_SIZE];
    uint32_t offset = (uint32_t)index * 4;
    enum xbe_read_result read = read_extent(root, offset, header, sizeof(header),
                                           scratch);
    if (read != XBE_READ_OK) {
        return read == XBE_READ_IO ? XDVDFS_IO : XDVDFS_FORMAT;
    }
    entry->length = header[13];
    entry->attributes = header[12];
    entry->file = (struct xdvdfs_file){
        .lba = le32(header + 4), .size = le32(header + 8),
        .volume_start = root->volume_start,
        /* Use the directory record so files sharing an extent have distinct IDs.
         * ID zero identifies the root directory. */
        .id = (uint64_t)root->lba * ATAPI_BLOCK_SIZE + offset + 1,
    };
    entry->children[0] = header[0] | (uint16_t)header[1] << 8;
    entry->children[1] = header[2] | (uint16_t)header[3] << 8;
    if (!entry->length || root->volume_start >= blocks ||
        (entry->file.size && !extent_fits(blocks - root->volume_start,
                                          entry->file.lba, entry->file.size))) {
        return XDVDFS_FORMAT;
    }
    read = read_extent(root, offset + sizeof(header), (uint8_t *)entry->name,
                       entry->length, scratch);
    return read == XBE_READ_OK ? XDVDFS_OK :
           read == XBE_READ_IO ? XDVDFS_IO : XDVDFS_FORMAT;
}

enum xdvdfs_result xdvdfs_read_entry(uint32_t blocks, const struct xdvdfs_file *root,
                                    uint16_t index, struct xdvdfs_entry *entry)
{
    struct sector_scratch scratch;
    scratch.valid = false;
    return read_entry(blocks, root, index, entry, &scratch);
}

static enum xdvdfs_result find_entry(uint32_t blocks, const struct xdvdfs_file *root,
                                    const char *key, unsigned key_size,
                                    struct xdvdfs_file *file, bool *directory,
                                    struct sector_scratch *scratch)
{
    if (!root->size) {
        return XDVDFS_NO_TITLE;
    }
    uint16_t index = 0, checkpoint = 0;
    unsigned steps = 0, interval = 1;
    for (;;) {
        struct xdvdfs_entry entry;
        enum xdvdfs_result result = read_entry(blocks, root, index, &entry, scratch);
        if (result != XDVDFS_OK) {
            return result;
        }
        int order = compare_name(key, key_size, (const uint8_t *)entry.name,
                                 entry.length);
        if (!order) {
            *directory = (entry.attributes & ATTR_DIRECTORY) != 0;
            *file = entry.file;
            return XDVDFS_OK;
        }
        index = entry.children[order < 0 ? 0 : 1];
        if (!index) {
            return XDVDFS_NO_TITLE;
        }
        /* A search always follows the same child from any given entry.
         * Check for a cycle without rereading sectors or limiting tree depth. */
        if (index == checkpoint) {
            return XDVDFS_FORMAT;
        }
        if (++steps == interval) {
            checkpoint = index;
            interval *= 2;
            steps = 0;
        }
    }
}

static bool separator(char ch)
{
    return ch == '/' || ch == '\\';
}

static enum xdvdfs_result lookup_at(uint32_t blocks, struct xdvdfs_file root,
                                    const char *path, unsigned length,
                                    struct xdvdfs_file *file, bool *directory,
                                    struct sector_scratch *scratch)
{
    while (length) {
        if (separator(*path)) {
            path++;
            length--;
            continue;
        }
        unsigned part = 0;
        while (part < length && !separator(path[part])) {
            part++;
        }
        unsigned next = part;
        while (next < length && separator(path[next])) {
            next++;
        }
        bool intermediate = next < length;
        if (part > 255) {
            return intermediate ? XDVDFS_PATH_NOT_FOUND : XDVDFS_NO_TITLE;
        }
        enum xdvdfs_result result = find_entry(blocks, &root, path, part, file,
                                                directory, scratch);
        if (result != XDVDFS_OK) {
            if (intermediate && result == XDVDFS_NO_TITLE) {
                return XDVDFS_PATH_NOT_FOUND;
            }
            return result;
        }
        if (!*directory) {
            if (intermediate) {
                return XDVDFS_PATH_NOT_FOUND;
            }
            return part == length ? XDVDFS_OK : XDVDFS_NO_TITLE;
        }
        root = *file;
        path += next;
        length -= next;
    }
    *file = root;
    *directory = true;
    return XDVDFS_OK;
}

enum xdvdfs_result xdvdfs_lookup_at(uint32_t blocks, const struct xdvdfs_file *root,
                                   const char *path, unsigned length,
                                   struct xdvdfs_file *file, bool *directory)
{
    struct sector_scratch scratch;
    scratch.valid = false;
    return lookup_at(blocks, *root, path, length, file, directory, &scratch);
}

enum xdvdfs_result xdvdfs_lookup(uint32_t blocks, const char *path, unsigned length,
                                struct xdvdfs_file *file, bool *directory)
{
    struct sector_scratch scratch;
    scratch.valid = false;
    /* XGD1 full-disc dumps start the game partition at byte 0x18300000. */
    /* Older emulator builds expose the entire XGD1 at its raw offset. */
    const uint32_t starts[] = { 0, 0x30600 };
    for (unsigned i = 0; i < sizeof(starts) / sizeof(*starts); i++) {
        uint32_t start = starts[i];
        if (blocks <= start + VOLUME_LBA) {
            continue;
        }
        if (atapi_read_block(start + VOLUME_LBA, scratch.data) != ATA_OK) {
            return XDVDFS_IO;
        }
        if (!matches_magic(scratch.data) ||
            !matches_magic(scratch.data + ATAPI_BLOCK_SIZE - (sizeof(magic) - 1))) {
            continue;
        }
        struct xdvdfs_file root = {
            .lba = le32(scratch.data + 20), .size = le32(scratch.data + 24),
            .volume_start = start,
        };
        if (root.size && !extent_fits(blocks - start, root.lba, root.size)) {
            return XDVDFS_FORMAT;
        }
        return lookup_at(blocks, root, path, length, file, directory, &scratch);
    }
    return XDVDFS_UNRECOGNIZED_VOLUME;
}

enum xdvdfs_result xdvdfs_open(uint32_t blocks, const char *path, unsigned length,
                               struct xdvdfs_file *file)
{
    bool directory;
    enum xdvdfs_result result = xdvdfs_lookup(blocks, path, length, file, &directory);
    return result == XDVDFS_OK && directory ? XDVDFS_NO_TITLE : result;
}

enum xdvdfs_result xdvdfs_open_default(uint32_t blocks, struct xdvdfs_file *file)
{
    static const char name[] = "default.xbe";
    return xdvdfs_open(blocks, name, sizeof(name) - 1, file);
}
