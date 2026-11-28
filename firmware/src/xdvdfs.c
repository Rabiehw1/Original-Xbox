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

static enum xbe_read_result read_extent(const struct xdvdfs_file *file,
                                        uint32_t offset, uint8_t *out,
                                        uint32_t size, uint8_t *scratch)
{
    if (offset > file->size || size > file->size - offset) {
        return XBE_READ_CORRUPT;
    }
    while (size) {
        uint32_t block = file->lba + offset / ATAPI_BLOCK_SIZE;
        uint32_t skip = offset % ATAPI_BLOCK_SIZE;
        uint32_t available = ATAPI_BLOCK_SIZE - skip;
        uint32_t chunk = size < available ? size : available;
        if (!skip && chunk == ATAPI_BLOCK_SIZE) {
            if (atapi_read_block(block, out) != ATA_OK) {
                return XBE_READ_IO;
            }
        } else {
            if (atapi_read_block(block, scratch) != ATA_OK) {
                return XBE_READ_IO;
            }
            for (uint32_t i = 0; i < chunk; i++) {
                out[i] = scratch[skip + i];
            }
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
    uint8_t scratch[ATAPI_BLOCK_SIZE];
    return read_extent(context, offset, buffer, size, scratch);
}

static int compare_default(const uint8_t *name, unsigned length)
{
    static const char title[] = "DEFAULT.XBE";
    for (unsigned i = 0; i < length && i < sizeof(title) - 1; i++) {
        unsigned ch = name[i];
        if (ch >= 'a' && ch <= 'z') {
            ch -= 'a' - 'A';
        }
        if (ch != (unsigned)title[i]) {
            return (int)title[i] - (int)ch;
        }
    }
    return (int)(sizeof(title) - 1) - (int)length;
}

enum xdvdfs_result xdvdfs_open_default(uint32_t blocks, struct xdvdfs_file *file)
{
    uint8_t scratch[ATAPI_BLOCK_SIZE];
    if (blocks <= VOLUME_LBA) {
        return XDVDFS_FORMAT;
    }
    if (atapi_read_block(VOLUME_LBA, scratch) != ATA_OK) {
        return XDVDFS_IO;
    }
    if (!matches_magic(scratch) ||
        !matches_magic(scratch + ATAPI_BLOCK_SIZE - (sizeof(magic) - 1))) {
        return XDVDFS_FORMAT;
    }
    struct xdvdfs_file root = {le32(scratch + 20), le32(scratch + 24)};
    if (!root.size) {
        return XDVDFS_NO_TITLE;
    }
    if (!extent_fits(blocks, root.lba, root.size)) {
        return XDVDFS_FORMAT;
    }

    uint32_t offset = 0;
    /* A directory child is a 16-bit offset in four-byte units. Bound the
     * search even on cyclic or deliberately unbalanced directory trees. */
    for (unsigned depth = 0; depth < 64; depth++) {
        uint8_t entry[DIRECTORY_ENTRY_SIZE];
        enum xbe_read_result read = read_extent(&root, offset, entry,
                                                sizeof(entry), scratch);
        if (read != XBE_READ_OK) {
            return read == XBE_READ_IO ? XDVDFS_IO : XDVDFS_FORMAT;
        }
        unsigned length = entry[13];
        uint8_t name[255];
        if (!length) {
            return XDVDFS_FORMAT;
        }
        read = read_extent(&root, offset + sizeof(entry), name, length, scratch);
        if (read != XBE_READ_OK) {
            return read == XBE_READ_IO ? XDVDFS_IO : XDVDFS_FORMAT;
        }

        int order = compare_default(name, length);
        if (!order) {
            if (entry[12] & ATTR_DIRECTORY) {
                return XDVDFS_NO_TITLE;
            }
            file->lba = le32(entry + 4);
            file->size = le32(entry + 8);
            return extent_fits(blocks, file->lba, file->size) ?
                   XDVDFS_OK : XDVDFS_FORMAT;
        }
        const uint8_t *link = entry + (order < 0 ? 0 : 2);
        uint32_t child = link[0] | (uint32_t)link[1] << 8;
        if (!child) {
            return XDVDFS_NO_TITLE;
        }
        offset = child * 4;
    }
    return XDVDFS_FORMAT;
}
