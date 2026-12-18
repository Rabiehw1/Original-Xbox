/*
 * Coppermine save import: reading a save ZIP and writing it onto the FATX
 * volume so an import either completes or leaves the disk as it was.
 *
 * Copyright (c) 2026 Rabiehw1
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * No QEMU code is used here, so tests/coppermine/save-import.c can run it on
 * the host against an in-memory disk.
 */
#ifndef COPPERMINE_SAVE_IMPORT_H
#define COPPERMINE_SAVE_IMPORT_H

#include <glib.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../firmware/src/fatx.h"

/* Limits on what an imported ZIP may hold. Xbox saves are small; these leave
 * a wide margin while keeping a hostile archive from exhausting memory. */
#define CM_ZIP_MAX_ENTRIES   4096u
#define CM_ZIP_MAX_FILE      (64u << 20)    /* one file, expanded */
#define CM_ZIP_MAX_TOTAL     (256u << 20)   /* all files, expanded */
#define CM_ZIP_MAX_DEPTH     8              /* folders below UDATA/<title> */

typedef struct CmZipFile {
    char *path;         /* normalised: '/' separators */
    uint8_t *data;
    uint32_t size;
} CmZipFile;

/* Reads every file in a ZIP held in memory (stored or deflated). Every
 * offset and length is checked against the buffer before it is used, and
 * the limits above apply. Returns an array of CmZipFile, or NULL with
 * *error set (free with g_free). */
GArray *cm_zip_read(const uint8_t *zip, size_t len, char **error);
void cm_zip_files_free(GArray *files);

/* True for an eight-digit hexadecimal title ID folder name. */
bool cm_is_title_id(const char *name);

/* A ZIP entry's path from its title ID folder down, e.g.
 * {"4c410015", "SAVE01", "save.dat"}, in *parts (free with g_strfreev).
 * Returns 1 for a save path, 0 for a file outside any title folder (not
 * imported) and -1 for a path that must not be imported at all: ".." or ".",
 * empty or over-long names, characters FATX can't store, or too deep. */
int cm_save_path(const char *path, char ***parts, int *count);

/* Writes the saves in files onto the volume under UDATA, replacing each
 * save folder the ZIP holds as a whole. Each folder is first written under a
 * temporary name beside it; only when every folder has been written are the
 * old folders swapped out and removed. On any failure the temporary folders
 * are removed and the existing saves are left exactly as they were. Title
 * files (TitleMeta.xbx, TitleImage.xbx) are only added where missing.
 * Returns FATX_OK or a FATX error. */
int cm_saves_import_volume(struct fatx_volume *volume, GArray *files,
                           uint32_t now);

#endif
