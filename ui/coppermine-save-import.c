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
 * ZIP layout: PKWARE APPNOTE.TXT (end of central directory record, central
 * directory file headers, local file headers). Only single-disk archives
 * without ZIP64 or encryption are read, which is what save tools write.
 */
#include "coppermine-save-import.h"

#include <string.h>
#include <zlib.h>

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

void cm_zip_files_free(GArray *files)
{
    if (!files) {
        return;
    }
    for (guint i = 0; i < files->len; i++) {
        g_free(g_array_index(files, CmZipFile, i).path);
        g_free(g_array_index(files, CmZipFile, i).data);
    }
    g_array_free(files, true);
}

static GArray *zip_fail(GArray *files, char **error, const char *message)
{
    cm_zip_files_free(files);
    *error = g_strdup(message);
    return NULL;
}

#define DAMAGED "The ZIP file is damaged or uses a format Coppermine can't read."

/* Expands one entry into a buffer of exactly usize bytes. */
static bool zip_expand(uint16_t method, const uint8_t *in, uint32_t csize,
                       uint8_t *out, uint32_t usize)
{
    if (method == 0) {
        if (csize != usize) {
            return false;
        }
        memcpy(out, in, usize);
        return true;
    }
    if (method != 8) {
        return false;
    }
    z_stream s = { 0 };
    if (inflateInit2(&s, -MAX_WBITS) != Z_OK) {
        return false;
    }
    s.next_in = (Bytef *)in;
    s.avail_in = csize;
    s.next_out = out;
    s.avail_out = usize;
    int r = inflate(&s, Z_FINISH);
    /* The stream must end exactly at the declared size: no more output
     * (Z_BUF_ERROR with avail_out 0) and no less. */
    bool ok = r == Z_STREAM_END && s.total_out == usize;
    inflateEnd(&s);
    return ok;
}

GArray *cm_zip_read(const uint8_t *z, size_t len, char **error)
{
    GArray *files = NULL;
    if (len < 22) {
        return zip_fail(files, error, "This isn't a ZIP file.");
    }
    /* End of central directory record: 22 bytes plus up to 65535 of comment */
    size_t eocd = SIZE_MAX;
    size_t lowest = len - 22 > 65535 ? len - 22 - 65535 : 0;
    for (size_t i = len - 22 + 1; i-- > lowest;) {
        if (get32(z + i) == 0x06054b50 && i + 22 + get16(z + i + 20) <= len) {
            eocd = i;
            break;
        }
    }
    if (eocd == SIZE_MAX) {
        return zip_fail(files, error, "This isn't a ZIP file.");
    }
    uint32_t disk = get16(z + eocd + 4), cd_disk = get16(z + eocd + 6);
    uint32_t here = get16(z + eocd + 8), count = get16(z + eocd + 10);
    uint64_t cd_size = get32(z + eocd + 12), cd_at = get32(z + eocd + 16);
    if (disk || cd_disk || here != count || count == 0xffff ||
        cd_size == 0xffffffffu || cd_at == 0xffffffffu ||
        cd_at + cd_size > eocd) {
        return zip_fail(files, error, DAMAGED);
    }
    if (count > CM_ZIP_MAX_ENTRIES) {
        return zip_fail(files, error, "This ZIP holds too many files to be a "
                        "save backup.");
    }
    const uint64_t cd_end = cd_at + cd_size;
    uint64_t pos = cd_at, total = 0;
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                             NULL);
    files = g_array_new(false, true, sizeof(CmZipFile));
    const char *problem = NULL;
    for (uint32_t i = 0; i < count && !problem; i++) {
        if (pos + 46 > cd_end || get32(z + pos) != 0x02014b50) {
            problem = DAMAGED;
            break;
        }
        uint16_t flags = get16(z + pos + 8), method = get16(z + pos + 10);
        uint32_t crc = get32(z + pos + 16);
        uint32_t csize = get32(z + pos + 20), usize = get32(z + pos + 24);
        uint16_t nlen = get16(z + pos + 28), xlen = get16(z + pos + 30),
                 clen = get16(z + pos + 32);
        uint64_t lho = get32(z + pos + 42);
        if (pos + 46 + nlen + xlen + clen > cd_end || (flags & 1) ||
            csize == 0xffffffffu || usize == 0xffffffffu) {
            problem = DAMAGED;      /* overruns, encryption or ZIP64 */
            break;
        }
        char *name = g_strndup((const char *)z + pos + 46, nlen);
        pos += 46 + (uint64_t)nlen + xlen + clen;
        if (strlen(name) != nlen) {
            g_free(name);
            problem = DAMAGED;      /* a NUL inside the name */
            break;
        }
        g_strdelimit(name, "\\", '/');
        if (!nlen || name[nlen - 1] == '/') {
            g_free(name);
            continue;               /* a folder */
        }
        /* The same file twice (FATX names ignore case) can't be imported
         * consistently. */
        char *key = g_ascii_strdown(name, -1);
        if (!g_hash_table_add(seen, key)) {
            g_free(name);
            problem = DAMAGED;
            break;
        }
        if (usize > CM_ZIP_MAX_FILE || total + usize > CM_ZIP_MAX_TOTAL) {
            g_free(name);
            problem = "This ZIP's files are too large to be a save backup.";
            break;
        }
        /* The local header and its data must lie before the central
         * directory, inside the buffer. */
        if (lho + 30 > cd_at || get32(z + lho) != 0x04034b50) {
            g_free(name);
            problem = DAMAGED;
            break;
        }
        uint64_t data_at = lho + 30 + get16(z + lho + 26) + get16(z + lho + 28);
        if (data_at + csize > cd_at) {
            g_free(name);
            problem = DAMAGED;
            break;
        }
        CmZipFile f = { name, g_malloc(usize ? usize : 1), usize };
        g_array_append_val(files, f);
        total += usize;
        if (!zip_expand(method, z + data_at, csize, f.data, usize) ||
            crc32(0, f.data, usize) != crc) {
            problem = DAMAGED;
        }
    }
    g_hash_table_unref(seen);
    if (problem) {
        return zip_fail(files, error, problem);
    }
    return files;
}

bool cm_is_title_id(const char *s)
{
    if (strlen(s) != 8) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        if (!g_ascii_isxdigit(s[i])) {
            return false;
        }
    }
    return true;
}

/* A name FATX can store (firmware/src/fatx.c, valid_new_name). */
static bool fatx_name_ok(const char *name)
{
    size_t n = strlen(name);
    if (!n || n > FATX_NAME_MAX || !strcmp(name, ".") || !strcmp(name, "..")) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)name[i];
        if (ch < 32 || ch >= 127 || strchr("\\/:*?\"<>|", ch)) {
            return false;
        }
    }
    return true;
}

int cm_save_path(const char *path, char ***out, int *count)
{
    *out = NULL;
    *count = 0;
    char **parts = g_strsplit(path, "/", -1);
    int n = g_strv_length(parts);
    for (int i = 0; i < n; i++) {
        /* Absolute paths, empty components, "." and ".." and drive letters
         * are never imported, wherever they appear. */
        if (!parts[i][0] || !strcmp(parts[i], ".") || !strcmp(parts[i], "..") ||
            strchr(parts[i], ':')) {
            g_strfreev(parts);
            return -1;
        }
    }
    for (int i = 0; i < n - 1; i++) {
        if (!cm_is_title_id(parts[i])) {
            continue;
        }
        int m = n - i;
        if (m > CM_ZIP_MAX_DEPTH + 2) {
            g_strfreev(parts);
            return -1;
        }
        char **rel = g_new0(char *, m + 1);
        for (int j = 0; j < m; j++) {
            rel[j] = g_strdup(parts[i + j]);
        }
        g_strfreev(parts);
        for (int j = 0; j < m; j++) {
            if (!fatx_name_ok(rel[j])) {
                g_strfreev(rel);
                return -1;
            }
        }
        *out = rel;
        *count = m;
        return 1;
    }
    g_strfreev(parts);
    return 0;
}

/* ---------------------------------------------------------------- volume */

static bool vol_lookup(struct fatx_volume *v, const char *path,
                       struct fatx_entry *e)
{
    return fatx_lookup(v, path, strlen(path), e) == FATX_OK;
}

static int delete_tree(struct fatx_volume *v, struct fatx_entry *dir, int depth)
{
    if (depth > CM_ZIP_MAX_DEPTH + 2) {
        return FATX_CORRUPT;
    }
    for (;;) {
        /* Restart the listing after each delete: slots move under us. */
        uint32_t index = 0;
        struct fatx_entry child;
        char name[FATX_NAME_MAX];
        uint32_t length;
        int r = fatx_next_entry(v, dir, &index, name, &length, &child);
        if (r == FATX_NOT_FOUND) {
            break;
        }
        if (r != FATX_OK) {
            return r;
        }
        r = (child.attributes & FATX_ATTR_DIRECTORY)
                ? delete_tree(v, &child, depth + 1)
                : fatx_delete(v, &child);
        if (r != FATX_OK) {
            return r;
        }
    }
    return fatx_delete(v, dir);
}

/* Finds or creates the folder `name` in the folder at `path`. */
static int ensure_dir(struct fatx_volume *v, const char *path, const char *name,
                      uint32_t now, struct fatx_entry *out, bool *created)
{
    char *full = path[0] ? g_strdup_printf("%s/%s", path, name) : g_strdup(name);
    bool found = vol_lookup(v, full, out);
    g_free(full);
    if (created) {
        *created = false;
    }
    if (found) {
        return (out->attributes & FATX_ATTR_DIRECTORY) ? FATX_OK
                                                      : FATX_NOT_DIRECTORY;
    }
    struct fatx_entry parent;
    int r = fatx_lookup(v, path, strlen(path), &parent);
    if (r != FATX_OK) {
        return r;
    }
    r = fatx_create(v, &parent, name, strlen(name), 1, now, out);
    if (r == FATX_OK && created) {
        *created = true;
    }
    return r;
}

static int write_file(struct fatx_volume *v, struct fatx_entry *dir,
                      const char *name, const CmZipFile *f, uint32_t now)
{
    struct fatx_entry file;
    int r = fatx_create(v, dir, name, strlen(name), 0, now, &file);
    if (r == FATX_OK && f->size) {
        r = fatx_write(v, &file, 0, f->data, f->size, now);
    }
    return r;
}

/* One save folder in the ZIP and its progress through the import. */
typedef struct Folder {
    char *title;        /* title ID as written in the ZIP */
    char *name;         /* save folder name */
    char stage[16];     /* temporary name it is written under */
    char old[16];       /* name the existing folder is moved to */
    bool staged, had_old, swapped;
} Folder;

static void folder_free(gpointer p)
{
    Folder *f = p;
    g_free(f->title);
    g_free(f->name);
    g_free(f);
}

static int delete_named(struct fatx_volume *v, const char *title,
                        const char *name)
{
    char *p = g_strdup_printf("UDATA/%s/%s", title, name);
    struct fatx_entry e;
    int r = vol_lookup(v, p, &e) ? ((e.attributes & FATX_ATTR_DIRECTORY)
                                        ? delete_tree(v, &e, 0)
                                        : fatx_delete(v, &e))
                                 : FATX_OK;
    g_free(p);
    return r;
}

static int rename_in_title(struct fatx_volume *v, const char *title,
                           const char *from, const char *to)
{
    char *tp = g_strdup_printf("UDATA/%s", title);
    char *fp = g_strdup_printf("UDATA/%s/%s", title, from);
    struct fatx_entry parent, entry;
    int r = FATX_NOT_FOUND;
    if (vol_lookup(v, tp, &parent) && vol_lookup(v, fp, &entry)) {
        r = fatx_rename(v, &parent, &entry, to, strlen(to));
    }
    g_free(tp);
    g_free(fp);
    return r;
}

/* Writes one folder's files under its temporary name. */
static int stage_folder(struct fatx_volume *v, GArray *files, Folder *f,
                        uint32_t now)
{
    int r = delete_named(v, f->title, f->stage);     /* an earlier crash */
    char *title_path = g_strdup_printf("UDATA/%s", f->title);
    struct fatx_entry stage;
    if (r == FATX_OK) {
        r = ensure_dir(v, title_path, f->stage, now, &stage, NULL);
    }
    f->staged = r == FATX_OK;
    char *stage_path = g_strdup_printf("%s/%s", title_path, f->stage);
    for (guint i = 0; i < files->len && r == FATX_OK; i++) {
        const CmZipFile *zf = &g_array_index(files, CmZipFile, i);
        char **rel;
        int n;
        if (cm_save_path(zf->path, &rel, &n) != 1 || n < 3 ||
            g_ascii_strcasecmp(rel[0], f->title) ||
            g_ascii_strcasecmp(rel[1], f->name)) {
            g_strfreev(rel);
            continue;
        }
        GString *dir_path = g_string_new(stage_path);
        struct fatx_entry dir = stage;
        for (int j = 2; j < n - 1 && r == FATX_OK; j++) {
            r = ensure_dir(v, dir_path->str, rel[j], now, &dir, NULL);
            g_string_append_printf(dir_path, "/%s", rel[j]);
        }
        if (r == FATX_OK) {
            r = write_file(v, &dir, rel[n - 1], zf, now);
        }
        g_string_free(dir_path, true);
        g_strfreev(rel);
    }
    g_free(stage_path);
    g_free(title_path);
    return r;
}

/* Puts every folder back as it was after a failed swap. */
static void undo_swaps(struct fatx_volume *v, GPtrArray *folders)
{
    for (guint i = folders->len; i-- > 0;) {
        Folder *f = g_ptr_array_index(folders, i);
        if (f->swapped) {
            rename_in_title(v, f->title, f->name, f->stage);
            f->swapped = false;
        }
        if (f->had_old) {
            rename_in_title(v, f->title, f->old, f->name);
            f->had_old = false;
        }
    }
}

int cm_saves_import_volume(struct fatx_volume *volume, GArray *files,
                           uint32_t now)
{
    struct fatx_volume *v = volume;
    GPtrArray *folders = g_ptr_array_new_with_free_func(folder_free);
    GPtrArray *new_titles = g_ptr_array_new_with_free_func(g_free);
    GPtrArray *new_title_files = g_ptr_array_new_with_free_func(g_free);
    GHashTable *keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                             NULL);
    int r = FATX_OK;

    /* Every entry is checked before anything is written. */
    for (guint i = 0; i < files->len && r == FATX_OK; i++) {
        char **rel;
        int n;
        int kind = cm_save_path(g_array_index(files, CmZipFile, i).path, &rel, &n);
        if (kind < 0) {
            r = FATX_INVALID;
        } else if (kind == 1 && n >= 3) {
            char *key = g_ascii_strdown(rel[0], -1);
            char *folder_key = g_strdup_printf("%s/%s", key, rel[1]);
            g_free(key);
            char *lower = g_ascii_strdown(folder_key, -1);
            g_free(folder_key);
            if (g_hash_table_add(keys, lower)) {
                Folder *f = g_new0(Folder, 1);
                f->title = g_strdup(rel[0]);
                f->name = g_strdup(rel[1]);
                g_snprintf(f->stage, sizeof f->stage, "~cmimport%04u",
                           folders->len);
                g_snprintf(f->old, sizeof f->old, "~cmprev%04u", folders->len);
                g_ptr_array_add(folders, f);
            }
        }
        g_strfreev(rel);
    }

    struct fatx_entry e;
    if (r == FATX_OK) {
        r = ensure_dir(v, "", "UDATA", now, &e, NULL);
    }
    /* Title folders, then each save folder under its temporary name */
    for (guint i = 0; i < folders->len && r == FATX_OK; i++) {
        Folder *f = g_ptr_array_index(folders, i);
        bool created;
        r = ensure_dir(v, "UDATA", f->title, now, &e, &created);
        if (r == FATX_OK && created) {
            g_ptr_array_add(new_titles, g_strdup(f->title));
        }
        if (r == FATX_OK) {
            r = stage_folder(v, files, f, now);
        }
    }
    /* Title files (name and image), only where missing */
    for (guint i = 0; i < files->len && r == FATX_OK; i++) {
        const CmZipFile *zf = &g_array_index(files, CmZipFile, i);
        char **rel;
        int n;
        if (cm_save_path(zf->path, &rel, &n) == 1 && n == 2) {
            char *p = g_strdup_printf("UDATA/%s/%s", rel[0], rel[1]);
            struct fatx_entry title;
            bool created;
            if (!vol_lookup(v, p, &e)) {
                r = ensure_dir(v, "UDATA", rel[0], now, &title, &created);
                if (r == FATX_OK && created) {
                    g_ptr_array_add(new_titles, g_strdup(rel[0]));
                }
                if (r == FATX_OK) {
                    r = write_file(v, &title, rel[1], zf, now);
                }
                if (r == FATX_OK) {
                    g_ptr_array_add(new_title_files, g_strdup(p));
                }
            }
            g_free(p);
        }
        g_strfreev(rel);
    }
    /* Swap: existing folder aside, staged folder into its place */
    for (guint i = 0; i < folders->len && r == FATX_OK; i++) {
        Folder *f = g_ptr_array_index(folders, i);
        r = delete_named(v, f->title, f->old);
        char *p = g_strdup_printf("UDATA/%s/%s", f->title, f->name);
        if (r == FATX_OK && vol_lookup(v, p, &e)) {
            r = rename_in_title(v, f->title, f->name, f->old);
            f->had_old = r == FATX_OK;
        }
        g_free(p);
        if (r == FATX_OK) {
            r = rename_in_title(v, f->title, f->stage, f->name);
            f->swapped = r == FATX_OK;
        }
    }

    if (r != FATX_OK) {
        undo_swaps(v, folders);
        for (guint i = 0; i < folders->len; i++) {
            Folder *f = g_ptr_array_index(folders, i);
            if (f->staged) {
                delete_named(v, f->title, f->stage);
            }
        }
        for (guint i = 0; i < new_title_files->len; i++) {
            if (vol_lookup(v, g_ptr_array_index(new_title_files, i), &e)) {
                fatx_delete(v, &e);
            }
        }
        for (guint i = 0; i < new_titles->len; i++) {
            char *p = g_strdup_printf("UDATA/%s",
                                      (char *)g_ptr_array_index(new_titles, i));
            if (vol_lookup(v, p, &e)) {
                fatx_delete(v, &e);     /* only succeeds while empty */
            }
            g_free(p);
        }
    } else {
        /* Committed: the replaced folders can go. A failure here leaves a
         * hidden ~cmprev folder, removed by the next import of that save. */
        for (guint i = 0; i < folders->len; i++) {
            Folder *f = g_ptr_array_index(folders, i);
            if (f->had_old) {
                delete_named(v, f->title, f->old);
            }
        }
    }
    g_hash_table_unref(keys);
    g_ptr_array_free(new_title_files, true);
    g_ptr_array_free(new_titles, true);
    g_ptr_array_free(folders, true);
    return r;
}
