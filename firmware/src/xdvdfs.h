/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XDVDFS_H
#define FW_XDVDFS_H

#include "xbe.h"

struct xdvdfs_file {
    uint32_t lba;
    uint32_t size;
};

enum xdvdfs_result {
    XDVDFS_OK,
    XDVDFS_IO,
    XDVDFS_FORMAT,
    XDVDFS_NO_TITLE,
};

enum xdvdfs_result xdvdfs_open(uint32_t blocks, const char *path, unsigned length,
                              struct xdvdfs_file *file);
enum xdvdfs_result xdvdfs_open_default(uint32_t blocks, struct xdvdfs_file *file);
enum xbe_read_result xdvdfs_read(const void *context, uint32_t offset,
                                void *buffer, uint32_t size);

#endif
