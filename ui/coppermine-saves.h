/*
 * Coppermine save manager: the saves in E:\UDATA on the emulated hard disk.
 *
 * Copyright (c) 2026 Rabiehw1
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef COPPERMINE_SAVES_H
#define COPPERMINE_SAVES_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CoppermineImage {
    int width, height;
    uint8_t *rgba;              /* width * height * 4, or NULL */
} CoppermineImage;

typedef struct CoppermineSave {
    char dir[43];               /* save folder name on disk */
    char *name;                 /* from SaveMeta.xbx, else the folder name */
    uint64_t size;              /* bytes in the folder */
    uint32_t modified;          /* FATX date << 16 | time */
    CoppermineImage icon;       /* the save's own image, if any */
} CoppermineSave;

typedef struct CoppermineSaveTitle {
    char title_id[9];           /* eight hex digits */
    char *name;                 /* from TitleMeta.xbx, else the title ID */
    CoppermineImage icon;       /* TitleImage.xbx */
    CoppermineSave *saves;
    int save_count;
    uint64_t size;
} CoppermineSaveTitle;

typedef struct CoppermineSaveList {
    CoppermineSaveTitle *titles;
    int count;
    uint64_t free_bytes;
    uint64_t total_bytes;
} CoppermineSaveList;

/* Each call returns false and sets *error (free it with g_free) on failure. */

/* Read the saves on the E: partition. The emulator keeps running. */
bool coppermine_saves_read(CoppermineSaveList *list, char **error);
void coppermine_saves_free(CoppermineSaveList *list);

/* Write a ZIP holding UDATA/<title>/... : one save (dir), a title's saves
 * (dir NULL) or all saves (title_id NULL). */
bool coppermine_saves_export(const char *title_id, const char *dir,
                             const char *zip_path, char **error);

/* The changes below pause the console, write to the disk and restart it,
 * so the running title can't keep stale copies of the disk. */

/* Add the saves in a ZIP. If a save folder of the same name exists and
 * replace is false, nothing is written and *conflict names it. */
bool coppermine_saves_import(const char *zip_path, bool replace,
                             char **conflict, char **error);
bool coppermine_saves_delete(const char *title_id, const char *dir,
                             char **error);

/* "2026-12-01 23:29" from a FATX timestamp; buf is at least 17 bytes. */
void coppermine_saves_format_time(uint32_t timestamp, char *buf, size_t size);

/* Decode an XPR0 image (as in TitleImage.xbx, SaveImage.xbx and the XBE
 * title image). Supports DXT1, DXT3, DXT5 and swizzled A8R8G8B8. */
bool coppermine_xpr_decode(const uint8_t *data, size_t size,
                           CoppermineImage *image);

/* Test automation hook, called once per frame with the lock held. */
void coppermine_saves_test_poll(void);

#ifdef __cplusplus
}
#endif

#endif
