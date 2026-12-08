/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XDVDFS_H
#define FW_XDVDFS_H

#include "xbe.h"
#include <stdbool.h>

struct xdvdfs_file {
    uint32_t lba;
    uint32_t size;
    uint32_t volume_start;
    uint64_t id;
};

enum xdvdfs_result {
    XDVDFS_OK,
    XDVDFS_IO,
    XDVDFS_FORMAT,
    XDVDFS_UNRECOGNIZED_VOLUME,
    XDVDFS_NO_TITLE,
    XDVDFS_PATH_NOT_FOUND,
};

struct xdvdfs_entry {
    struct xdvdfs_file file;
    uint16_t children[2];
    uint8_t attributes, length;
    char name[255];
};

enum xdvdfs_result xdvdfs_lookup(uint32_t blocks, const char *path, unsigned length,
                                struct xdvdfs_file *file, bool *directory);
enum xdvdfs_result xdvdfs_lookup_at(uint32_t blocks, const struct xdvdfs_file *root,
                                   const char *path, unsigned length,
                                   struct xdvdfs_file *file, bool *directory);
enum xdvdfs_result xdvdfs_read_entry(uint32_t blocks, const struct xdvdfs_file *root,
                                    uint16_t index, struct xdvdfs_entry *entry);
enum xdvdfs_result xdvdfs_open(uint32_t blocks, const char *path, unsigned length,
                              struct xdvdfs_file *file);
enum xdvdfs_result xdvdfs_open_default(uint32_t blocks, struct xdvdfs_file *file);
enum xbe_read_result xdvdfs_read(const void *context, uint32_t offset,
                                void *buffer, uint32_t size);

#endif
