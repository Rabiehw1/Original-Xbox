/*
 * Coppermine save manager: the saves in E:\UDATA on the emulated hard disk.
 *
 * Copyright (c) 2026 Rabiehw1
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * The disk is read and written with the firmware's own FATX code
 * (firmware/src/fatx.c). Save layout (UDATA/<title id>/<save folder>,
 * TitleMeta.xbx, SaveMeta.xbx, TitleImage.xbx, SaveImage.xbx) and the XPR0
 * image header: xboxdevwiki.net ("Hard Drive", "Saved Games", "XPR");
 * confirmed on a Coppermine disk. DXT1/3/5 block layouts: the S3TC
 * specification (EXT_texture_compression_s3tc). ZIP: PKWARE APPNOTE.TXT.
 */
#include "qemu/osdep.h"
#include "system/block-backend.h"
#include "system/runstate.h"
#include "coppermine-saves.h"
#include "../firmware/src/fatx.h"
#include "../firmware/src/xbox-hdd-layout.h"
#include <glib.h>
#include <zlib.h>
#include <time.h>

#define E_PARTITION 1

/* ------------------------------------------------------------------ disk */

typedef struct Disk {
    BlockBackend *blk;
    uint64_t base;
    struct fatx_volume volume;
} Disk;

static int disk_read_sector(void *opaque, uint32_t lba, void *buffer)
{
    Disk *d = opaque;
    return blk_pread(d->blk, d->base + (uint64_t)lba * FATX_SECTOR_SIZE,
                     FATX_SECTOR_SIZE, buffer, 0) < 0 ? -1 : 0;
}

static int disk_read_sectors(void *opaque, uint32_t lba, uint32_t count,
                             void *buffer)
{
    Disk *d = opaque;
    return blk_pread(d->blk, d->base + (uint64_t)lba * FATX_SECTOR_SIZE,
                     (int64_t)count * FATX_SECTOR_SIZE, buffer, 0) < 0 ? -1 : 0;
}

static int disk_write_sectors(void *opaque, uint32_t lba, uint32_t count,
                              const void *buffer)
{
    Disk *d = opaque;
    return blk_pwrite(d->blk, d->base + (uint64_t)lba * FATX_SECTOR_SIZE,
                      (int64_t)count * FATX_SECTOR_SIZE, buffer, 0) < 0 ? -1 : 0;
}

static bool disk_open(Disk *d, bool writable, char **error)
{
    memset(d, 0, sizeof(*d));
    d->blk = blk_by_name("ide0-hd0");
    if (!d->blk || !blk_is_inserted(d->blk)) {
        *error = g_strdup("No hard disk is attached.");
        return false;
    }
    const struct xbox_hdd_partition *e = &xbox_hdd_partitions[E_PARTITION];
    d->base = (uint64_t)e->start * FATX_SECTOR_SIZE;
    int r = writable
        ? fatx_mount_rw(&d->volume, e->sectors, disk_read_sector,
                        disk_write_sectors, d)
        : fatx_mount(&d->volume, e->sectors, disk_read_sector, d);
    if (r != FATX_OK) {
        *error = g_strdup("The E: partition isn't formatted yet. Run a game "
                          "that saves once, then try again.");
        return false;
    }
    d->volume.read_sectors = disk_read_sectors;
    return true;
}

static const char *fatx_message(int r)
{
    switch (r) {
    case FATX_FULL: return "The disk is full.";
    case FATX_EXISTS: return "A file of that name already exists.";
    case FATX_NOT_FOUND: case FATX_PATH_NOT_FOUND: return "The save wasn't found.";
    case FATX_CORRUPT: return "The disk's file system is damaged.";
    case FATX_IO: return "The disk couldn't be read or written.";
    default: return "The disk operation failed.";
    }
}

static uint32_t fatx_now(void)
{
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    int year = tm.tm_year + 1900 - 2000;
    if (year < 0) {
        year = 0;
    }
    uint32_t date = (year << 9) | ((tm.tm_mon + 1) << 5) | tm.tm_mday;
    uint32_t tod = (tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2);
    return date << 16 | tod;
}

void coppermine_saves_format_time(uint32_t ts, char *buf, size_t size)
{
    uint32_t date = ts >> 16, tod = ts & 0xffff;
    if (!date) {
        snprintf(buf, size, "-");
        return;
    }
    snprintf(buf, size, "%04u-%02u-%02u %02u:%02u", 2000 + (date >> 9),
             (date >> 5) & 15, date & 31, tod >> 11, (tod >> 5) & 63);
}

/* A directory listing entry */
typedef struct Item {
    char name[FATX_NAME_MAX + 1];
    struct fatx_entry entry;
} Item;

/* Lists a directory; returns a GArray of Item, or NULL on error. */
static GArray *list_dir(Disk *d, const struct fatx_entry *dir)
{
    GArray *items = g_array_new(false, true, sizeof(Item));
    uint32_t index = 0;
    for (;;) {
        Item it = { 0 };
        uint32_t length = 0;
        int r = fatx_next_entry(&d->volume, dir, &index, it.name, &length,
                                &it.entry);
        if (r == FATX_NOT_FOUND) {
            break;
        }
        if (r != FATX_OK) {
            g_array_free(items, true);
            return NULL;
        }
        it.name[MIN(length, FATX_NAME_MAX)] = 0;
        g_array_append_val(items, it);
    }
    return items;
}

static bool lookup(Disk *d, const char *path, struct fatx_entry *entry)
{
    return fatx_lookup(&d->volume, path, strlen(path), entry) == FATX_OK;
}

static uint8_t *read_whole(Disk *d, struct fatx_entry *entry, size_t limit)
{
    if (entry->size == 0 || entry->size > limit) {
        return NULL;
    }
    uint8_t *data = g_malloc(entry->size);
    if (fatx_read_entry(&d->volume, entry, 0, data, entry->size) != FATX_OK) {
        g_free(data);
        return NULL;
    }
    return data;
}

static Item *find_item(GArray *items, const char *name)
{
    for (guint i = 0; i < items->len; i++) {
        Item *it = &g_array_index(items, Item, i);
        if (!g_ascii_strcasecmp(it->name, name)) {
            return it;
        }
    }
    return NULL;
}

/* "Key=value" from a UTF-16 .xbx metadata file, from its [default] section
 * or the part before any section. */
static char *meta_value(Disk *d, struct fatx_entry *entry, const char *key)
{
    uint8_t *data = read_whole(d, entry, 64 * 1024);
    if (!data) {
        return NULL;
    }
    gsize skip = entry->size >= 2 && data[0] == 0xff && data[1] == 0xfe ? 2 : 0;
    char *text = g_utf16_to_utf8((gunichar2 *)(data + skip),
                                 (entry->size - skip) / 2, NULL, NULL, NULL);
    g_free(data);
    if (!text) {
        return NULL;
    }
    char *result = NULL;
    bool in_default = true;
    char **lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l && !result; l++) {
        char *line = g_strstrip(*l);
        if (line[0] == '[') {
            in_default = !g_ascii_strncasecmp(line, "[default]", 9);
            continue;
        }
        size_t klen = strlen(key);
        if (in_default && !g_ascii_strncasecmp(line, key, klen) &&
            line[klen] == '=') {
            result = g_strdup(line + klen + 1);
        }
    }
    g_strfreev(lines);
    g_free(text);
    return result;
}

static void load_image(Disk *d, struct fatx_entry *entry, CoppermineImage *img)
{
    uint8_t *data = read_whole(d, entry, 1024 * 1024);
    if (data) {
        coppermine_xpr_decode(data, entry->size, img);
        g_free(data);
    }
}

static uint64_t dir_size(Disk *d, struct fatx_entry *dir, int depth)
{
    GArray *items = list_dir(d, dir);
    uint64_t total = 0;
    if (!items) {
        return 0;
    }
    for (guint i = 0; i < items->len; i++) {
        Item *it = &g_array_index(items, Item, i);
        if (it->entry.attributes & FATX_ATTR_DIRECTORY) {
            if (depth < 8) {
                total += dir_size(d, &it->entry, depth + 1);
            }
        } else {
            total += it->entry.size;
        }
    }
    g_array_free(items, true);
    return total;
}

static bool is_title_id(const char *s)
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

bool coppermine_saves_read(CoppermineSaveList *list, char **error)
{
    memset(list, 0, sizeof(*list));
    Disk d;
    if (!disk_open(&d, false, error)) {
        return false;
    }
    uint32_t free_clusters = 0;
    if (fatx_free_clusters(&d.volume, &free_clusters) == FATX_OK) {
        list->free_bytes = (uint64_t)free_clusters *
                           d.volume.sectors_per_cluster * FATX_SECTOR_SIZE;
    }
    list->total_bytes = (uint64_t)d.volume.cluster_count *
                        d.volume.sectors_per_cluster * FATX_SECTOR_SIZE;

    struct fatx_entry udata;
    if (!lookup(&d, "UDATA", &udata)) {
        return true;    /* no saves yet */
    }
    GArray *titles = list_dir(&d, &udata);
    if (!titles) {
        *error = g_strdup(fatx_message(FATX_CORRUPT));
        return false;
    }
    GArray *out = g_array_new(false, true, sizeof(CoppermineSaveTitle));
    for (guint i = 0; i < titles->len; i++) {
        Item *t = &g_array_index(titles, Item, i);
        if (!(t->entry.attributes & FATX_ATTR_DIRECTORY) ||
            !is_title_id(t->name)) {
            continue;
        }
        CoppermineSaveTitle title = { 0 };
        g_strlcpy(title.title_id, t->name, sizeof(title.title_id));
        GArray *items = list_dir(&d, &t->entry);
        if (!items) {
            continue;
        }
        Item *meta = find_item(items, "TitleMeta.xbx");
        if (meta) {
            title.name = meta_value(&d, &meta->entry, "TitleName");
        }
        if (!title.name) {
            title.name = g_strdup(title.title_id);
        }
        Item *image = find_item(items, "TitleImage.xbx");
        if (image) {
            load_image(&d, &image->entry, &title.icon);
        }
        GArray *saves = g_array_new(false, true, sizeof(CoppermineSave));
        for (guint j = 0; j < items->len; j++) {
            Item *s = &g_array_index(items, Item, j);
            if (!(s->entry.attributes & FATX_ATTR_DIRECTORY)) {
                title.size += s->entry.size;
                continue;
            }
            CoppermineSave save = { 0 };
            g_strlcpy(save.dir, s->name, sizeof(save.dir));
            save.modified = s->entry.times[1];
            save.size = dir_size(&d, &s->entry, 0);
            title.size += save.size;
            GArray *files = list_dir(&d, &s->entry);
            if (files) {
                Item *sm = find_item(files, "SaveMeta.xbx");
                if (sm) {
                    save.name = meta_value(&d, &sm->entry, "Name");
                }
                Item *si = find_item(files, "SaveImage.xbx");
                if (si) {
                    load_image(&d, &si->entry, &save.icon);
                }
                g_array_free(files, true);
            }
            if (!save.name) {
                save.name = g_strdup(save.dir);
            }
            g_array_append_val(saves, save);
        }
        title.save_count = saves->len;
        title.saves = (CoppermineSave *)g_array_free(saves, false);
        g_array_free(items, true);
        g_array_append_val(out, title);
    }
    g_array_free(titles, true);
    list->count = out->len;
    list->titles = (CoppermineSaveTitle *)g_array_free(out, false);
    return true;
}

void coppermine_saves_free(CoppermineSaveList *list)
{
    for (int i = 0; i < list->count; i++) {
        CoppermineSaveTitle *t = &list->titles[i];
        for (int j = 0; j < t->save_count; j++) {
            g_free(t->saves[j].name);
            g_free(t->saves[j].icon.rgba);
        }
        g_free(t->saves);
        g_free(t->name);
        g_free(t->icon.rgba);
    }
    g_free(list->titles);
    memset(list, 0, sizeof(*list));
}

/* ------------------------------------------------------------------- zip */

typedef struct ZipEntry {
    char *name;
    uint32_t crc, size, offset;
    uint16_t time, date;
} ZipEntry;

typedef struct ZipWriter {
    FILE *f;
    GArray *entries;
    bool failed;
} ZipWriter;

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}
static uint16_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void zip_add(ZipWriter *z, const char *name, const uint8_t *data,
                    uint32_t size, uint32_t fatx_time)
{
    ZipEntry e = { 0 };
    e.name = g_strdup(name);
    e.crc = crc32(0, data, size);
    e.size = size;
    e.offset = ftell(z->f);
    /* FATX years count from 2000, ZIP (DOS) years from 1980 */
    uint32_t date = fatx_time >> 16;
    e.date = date ? (uint16_t)(date + (20 << 9)) : (1 << 5) | 1;
    e.time = fatx_time & 0xffff;
    uint8_t h[30] = { 0 };
    put32(h, 0x04034b50);
    put16(h + 4, 20);
    put16(h + 10, e.time);
    put16(h + 12, e.date);
    put32(h + 14, e.crc);
    put32(h + 18, size);
    put32(h + 22, size);
    put16(h + 26, strlen(name));
    if (fwrite(h, 30, 1, z->f) != 1 ||
        fwrite(name, strlen(name), 1, z->f) != 1 ||
        (size && fwrite(data, size, 1, z->f) != 1)) {
        z->failed = true;
    }
    g_array_append_val(z->entries, e);
}

static bool zip_finish(ZipWriter *z)
{
    uint32_t start = ftell(z->f);
    for (guint i = 0; i < z->entries->len; i++) {
        ZipEntry *e = &g_array_index(z->entries, ZipEntry, i);
        uint8_t h[46] = { 0 };
        put32(h, 0x02014b50);
        put16(h + 4, 20);
        put16(h + 6, 20);
        put16(h + 12, e->time);
        put16(h + 14, e->date);
        put32(h + 16, e->crc);
        put32(h + 20, e->size);
        put32(h + 24, e->size);
        put16(h + 28, strlen(e->name));
        put32(h + 42, e->offset);
        if (fwrite(h, 46, 1, z->f) != 1 ||
            fwrite(e->name, strlen(e->name), 1, z->f) != 1) {
            z->failed = true;
        }
        g_free(e->name);
    }
    uint32_t end = ftell(z->f);
    uint8_t eocd[22] = { 0 };
    put32(eocd, 0x06054b50);
    put16(eocd + 8, z->entries->len);
    put16(eocd + 10, z->entries->len);
    put32(eocd + 12, end - start);
    put32(eocd + 16, start);
    if (fwrite(eocd, 22, 1, z->f) != 1) {
        z->failed = true;
    }
    g_array_free(z->entries, true);
    bool ok = !z->failed && fclose(z->f) == 0;
    return ok;
}

/* Adds a folder and everything in it under prefix/ */
static bool zip_dir(Disk *d, ZipWriter *z, struct fatx_entry *dir,
                    const char *prefix, int depth)
{
    GArray *items = list_dir(d, dir);
    if (!items) {
        return false;
    }
    bool ok = true;
    for (guint i = 0; i < items->len && ok; i++) {
        Item *it = &g_array_index(items, Item, i);
        char *path = g_strdup_printf("%s/%s", prefix, it->name);
        if (it->entry.attributes & FATX_ATTR_DIRECTORY) {
            ok = depth < 8 && zip_dir(d, z, &it->entry, path, depth + 1);
        } else {
            uint8_t *data = it->entry.size ? read_whole(d, &it->entry, 64u << 20)
                                           : NULL;
            if (it->entry.size && !data) {
                ok = false;
            } else {
                zip_add(z, path, data, it->entry.size, it->entry.times[1]);
            }
            g_free(data);
        }
        g_free(path);
    }
    g_array_free(items, true);
    return ok;
}

bool coppermine_saves_export(const char *title_id, const char *dir,
                             const char *zip_path, char **error)
{
    Disk d;
    if (!disk_open(&d, false, error)) {
        return false;
    }
    ZipWriter z = { 0 };
    z.f = fopen(zip_path, "wb");
    if (!z.f) {
        *error = g_strdup_printf("Couldn't create %s.", zip_path);
        return false;
    }
    z.entries = g_array_new(false, true, sizeof(ZipEntry));
    bool ok = true;
    struct fatx_entry udata, title, save;
    if (!lookup(&d, "UDATA", &udata)) {
        ok = false;
    } else if (!title_id) {
        ok = zip_dir(&d, &z, &udata, "UDATA", 0);
    } else {
        char *tpath = g_strdup_printf("UDATA/%s", title_id);
        ok = lookup(&d, tpath, &title);
        if (ok && !dir) {
            ok = zip_dir(&d, &z, &title, tpath, 0);
        } else if (ok) {
            /* The save, plus the title's own files (name and image) */
            GArray *items = list_dir(&d, &title);
            ok = items != NULL;
            for (guint i = 0; ok && i < items->len; i++) {
                Item *it = &g_array_index(items, Item, i);
                if (it->entry.attributes & FATX_ATTR_DIRECTORY) {
                    continue;
                }
                uint8_t *data = read_whole(&d, &it->entry, 4u << 20);
                char *p = g_strdup_printf("%s/%s", tpath, it->name);
                if (data || !it->entry.size) {
                    zip_add(&z, p, data, it->entry.size, it->entry.times[1]);
                }
                g_free(p);
                g_free(data);
            }
            if (items) {
                g_array_free(items, true);
            }
            char *spath = g_strdup_printf("%s/%s", tpath, dir);
            ok = ok && lookup(&d, spath, &save) &&
                 zip_dir(&d, &z, &save, spath, 0);
            g_free(spath);
        }
        g_free(tpath);
    }
    if (!zip_finish(&z) || !ok) {
        remove(zip_path);
        *error = g_strdup(ok ? "Couldn't write the ZIP file."
                             : "The save couldn't be read from the disk.");
        return false;
    }
    return true;
}

typedef struct ZipFile {
    char *path;         /* normalised: '/' separators */
    uint8_t *data;
    uint32_t size;
} ZipFile;

static void zip_files_free(GArray *files)
{
    for (guint i = 0; i < files->len; i++) {
        g_free(g_array_index(files, ZipFile, i).path);
        g_free(g_array_index(files, ZipFile, i).data);
    }
    g_array_free(files, true);
}

/* Reads every file in a ZIP (stored or deflated). */
static GArray *zip_read(const char *path, char **error)
{
    gchar *buf = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &buf, &len, NULL)) {
        *error = g_strdup_printf("Couldn't read %s.", path);
        return NULL;
    }
    const uint8_t *z = (const uint8_t *)buf;
    gssize eocd = -1;
    for (gssize i = (gssize)len - 22; i >= 0 && i >= (gssize)len - 22 - 65535; i--) {
        if (get32(z + i) == 0x06054b50) {
            eocd = i;
            break;
        }
    }
    if (eocd < 0) {
        g_free(buf);
        *error = g_strdup("This isn't a ZIP file.");
        return NULL;
    }
    uint32_t count = get16(z + eocd + 10);
    uint32_t pos = get32(z + eocd + 16);
    GArray *files = g_array_new(false, true, sizeof(ZipFile));
    for (uint32_t i = 0; i < count; i++) {
        if (pos + 46 > len || get32(z + pos) != 0x02014b50) {
            goto bad;
        }
        uint16_t method = get16(z + pos + 10);
        uint32_t csize = get32(z + pos + 20), usize = get32(z + pos + 24);
        uint16_t nlen = get16(z + pos + 28), xlen = get16(z + pos + 30),
                 clen = get16(z + pos + 32);
        uint32_t lho = get32(z + pos + 42);
        uint32_t crc = get32(z + pos + 16);
        if (pos + 46 + nlen > len) {
            goto bad;
        }
        char *name = g_strndup((const char *)z + pos + 46, nlen);
        pos += 46 + nlen + xlen + clen;
        g_strdelimit(name, "\\", '/');
        if (!nlen || name[nlen - 1] == '/') {
            g_free(name);
            continue;   /* a folder */
        }
        if (lho + 30 > len || get32(z + lho) != 0x04034b50 ||
            usize > (64u << 20)) {
            g_free(name);
            goto bad;
        }
        uint32_t data_at = lho + 30 + get16(z + lho + 26) + get16(z + lho + 28);
        if (data_at + csize > len) {
            g_free(name);
            goto bad;
        }
        ZipFile f = { name, g_malloc(usize ? usize : 1), usize };
        bool ok = false;
        if (method == 0 && csize == usize) {
            memcpy(f.data, z + data_at, usize);
            ok = true;
        } else if (method == 8) {
            z_stream s = { 0 };
            if (inflateInit2(&s, -MAX_WBITS) == Z_OK) {
                s.next_in = (Bytef *)z + data_at;
                s.avail_in = csize;
                s.next_out = f.data;
                s.avail_out = usize;
                int r = inflate(&s, Z_FINISH);
                ok = (r == Z_STREAM_END || (r == Z_OK && s.avail_out == 0)) &&
                     s.total_out == usize;
                inflateEnd(&s);
            }
        }
        g_array_append_val(files, f);
        if (!ok || crc32(0, f.data, usize) != crc) {
            goto bad;
        }
    }
    g_free(buf);
    return files;
bad:
    zip_files_free(files);
    g_free(buf);
    *error = g_strdup("The ZIP file is damaged or uses a format Coppermine "
                      "can't read.");
    return NULL;
}

/* ---------------------------------------------------------------- change */

/* Pause the console before writing, so nothing in it touches the disk. */
static bool begin_change(Disk *d, char **error)
{
    vm_stop(RUN_STATE_PAUSED);
    bdrv_drain_all();
    return disk_open(d, true, error);
}

/* Flush and restart: the title and kernel must not keep stale disk data. */
static void end_change(Disk *d)
{
    if (d->blk) {
        blk_flush(d->blk);
    }
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    vm_start();
}

static bool ensure_dir(Disk *d, const char *path, const char *name,
                       struct fatx_entry *out, int *result)
{
    char *full = path[0] ? g_strdup_printf("%s/%s", path, name) : g_strdup(name);
    bool found = lookup(d, full, out);
    g_free(full);
    if (found) {
        return true;
    }
    struct fatx_entry parent;
    if (path[0] ? !lookup(d, path, &parent)
                : fatx_lookup(&d->volume, "", 0, &parent) != FATX_OK) {
        *result = FATX_PATH_NOT_FOUND;
        return false;
    }
    *result = fatx_create(&d->volume, &parent, name, strlen(name), 1,
                          fatx_now(), out);
    return *result == FATX_OK;
}

static int delete_tree(Disk *d, struct fatx_entry *dir, int depth)
{
    GArray *items = list_dir(d, dir);
    if (!items) {
        return FATX_CORRUPT;
    }
    int r = FATX_OK;
    for (guint i = 0; i < items->len && r == FATX_OK; i++) {
        Item *it = &g_array_index(items, Item, i);
        if ((it->entry.attributes & FATX_ATTR_DIRECTORY) && depth < 8) {
            r = delete_tree(d, &it->entry, depth + 1);
        } else {
            r = fatx_delete(&d->volume, &it->entry);
        }
    }
    g_array_free(items, true);
    return r == FATX_OK ? fatx_delete(&d->volume, dir) : r;
}

/* Writes one file at a path made of folders under UDATA, creating them. */
static int write_path(Disk *d, char **parts, int count, const ZipFile *f,
                      bool overwrite)
{
    GString *path = g_string_new("UDATA");
    struct fatx_entry dir;
    int r = FATX_OK;
    for (int i = 0; i < count - 1 && r == FATX_OK; i++) {
        ensure_dir(d, path->str, parts[i], &dir, &r);
        g_string_append_printf(path, "/%s", parts[i]);
    }
    if (r == FATX_OK) {
        const char *name = parts[count - 1];
        char *full = g_strdup_printf("%s/%s", path->str, name);
        struct fatx_entry file;
        if (lookup(d, full, &file)) {
            if (overwrite) {
                r = fatx_delete(&d->volume, &file);
            } else {
                g_free(full);
                g_string_free(path, true);
                return FATX_OK;     /* keep the existing title files */
            }
        }
        if (r == FATX_OK) {
            r = fatx_create(&d->volume, &dir, name, strlen(name), 0,
                            fatx_now(), &file);
        }
        if (r == FATX_OK && f->size) {
            r = fatx_write(&d->volume, &file, 0, f->data, f->size, fatx_now());
        }
        g_free(full);
    }
    g_string_free(path, true);
    return r;
}

/* The path of a file in a ZIP from its title ID down, e.g.
 * "4c410015/SAVE01/save.dat"; NULL if it has no title ID folder. */
static char **title_relative(const char *path, int *count)
{
    char **parts = g_strsplit(path, "/", -1);
    int n = g_strv_length(parts);
    for (int i = 0; i < n - 1; i++) {
        if (is_title_id(parts[i])) {
            char **rel = g_new0(char *, n - i + 1);
            for (int j = i; j < n; j++) {
                rel[j - i] = g_strdup(parts[j]);
            }
            g_strfreev(parts);
            *count = n - i;
            for (int j = 0; j < *count; j++) {
                if (!rel[j][0] || strlen(rel[j]) > FATX_NAME_MAX ||
                    !strcmp(rel[j], "..") || !strcmp(rel[j], ".")) {
                    g_strfreev(rel);
                    return NULL;
                }
            }
            return rel;
        }
    }
    g_strfreev(parts);
    return NULL;
}

bool coppermine_saves_import(const char *zip_path, bool replace,
                             char **conflict, char **error)
{
    *conflict = NULL;
    GArray *files = zip_read(zip_path, error);
    if (!files) {
        return false;
    }
    /* Which save folders the ZIP holds, as "<title>/<folder>" */
    GHashTable *folders = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    bool any = false;
    for (guint i = 0; i < files->len; i++) {
        int n = 0;
        char **rel = title_relative(g_array_index(files, ZipFile, i).path, &n);
        if (rel) {
            any = true;
            if (n >= 3) {
                g_hash_table_add(folders, g_strdup_printf("%s/%s", rel[0], rel[1]));
            }
            g_strfreev(rel);
        }
    }
    if (!any) {
        zip_files_free(files);
        g_hash_table_unref(folders);
        *error = g_strdup("This ZIP has no Xbox saves in it (no folder named "
                          "after a title ID, such as UDATA/4c410015).");
        return false;
    }

    Disk d;
    if (!disk_open(&d, false, error)) {
        zip_files_free(files);
        g_hash_table_unref(folders);
        return false;
    }
    /* Look for saves that are already there before changing anything */
    GHashTableIter it;
    gpointer key;
    g_hash_table_iter_init(&it, folders);
    while (!replace && g_hash_table_iter_next(&it, &key, NULL)) {
        char *p = g_strdup_printf("UDATA/%s", (char *)key);
        struct fatx_entry e;
        if (lookup(&d, p, &e)) {
            *conflict = g_strdup(strchr(key, '/') + 1);
        }
        g_free(p);
        if (*conflict) {
            zip_files_free(files);
            g_hash_table_unref(folders);
            return false;
        }
    }

    if (!begin_change(&d, error)) {
        zip_files_free(files);
        g_hash_table_unref(folders);
        vm_start();
        return false;
    }
    int r = FATX_OK;
    struct fatx_entry udata;
    if (!lookup(&d, "UDATA", &udata)) {
        ensure_dir(&d, "", "UDATA", &udata, &r);
    }
    /* Replace whole save folders, so no old files are left mixed in */
    g_hash_table_iter_init(&it, folders);
    while (r == FATX_OK && g_hash_table_iter_next(&it, &key, NULL)) {
        char *p = g_strdup_printf("UDATA/%s", (char *)key);
        struct fatx_entry e;
        if (lookup(&d, p, &e)) {
            r = delete_tree(&d, &e, 0);
        }
        g_free(p);
    }
    for (guint i = 0; i < files->len && r == FATX_OK; i++) {
        ZipFile *f = &g_array_index(files, ZipFile, i);
        int n = 0;
        char **rel = title_relative(f->path, &n);
        if (rel) {
            /* Title files (name, image) are only added if missing */
            r = write_path(&d, rel, n, f, n >= 3);
            g_strfreev(rel);
        }
    }
    end_change(&d);
    zip_files_free(files);
    g_hash_table_unref(folders);
    if (r != FATX_OK) {
        *error = g_strdup(fatx_message(r));
        return false;
    }
    return true;
}

bool coppermine_saves_delete(const char *title_id, const char *dir,
                             char **error)
{
    Disk d;
    if (!begin_change(&d, error)) {
        vm_start();
        return false;
    }
    char *path = dir ? g_strdup_printf("UDATA/%s/%s", title_id, dir)
                     : g_strdup_printf("UDATA/%s", title_id);
    struct fatx_entry e;
    int r = lookup(&d, path, &e) ? delete_tree(&d, &e, 0) : FATX_NOT_FOUND;
    g_free(path);
    end_change(&d);
    if (r != FATX_OK) {
        *error = g_strdup(fatx_message(r));
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------- xpr */

static void rgb565(uint16_t c, uint8_t *out)
{
    out[0] = ((c >> 11) & 31) * 255 / 31;
    out[1] = ((c >> 5) & 63) * 255 / 63;
    out[2] = (c & 31) * 255 / 31;
}

/* One 4x4 colour block. DXT1 blocks with c0 <= c1 have a transparent colour;
 * DXT3/5 colour blocks always use four colours. */
static void decode_color_block(const uint8_t *b, uint8_t px[16][4], bool dxt1)
{
    uint16_t c0 = get16(b), c1 = get16(b + 2);
    uint8_t c[4][4];
    rgb565(c0, c[0]);
    rgb565(c1, c[1]);
    c[0][3] = c[1][3] = 255;
    if (c0 > c1 || !dxt1) {
        for (int k = 0; k < 3; k++) {
            c[2][k] = (2 * c[0][k] + c[1][k]) / 3;
            c[3][k] = (c[0][k] + 2 * c[1][k]) / 3;
        }
        c[2][3] = c[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) {
            c[2][k] = (c[0][k] + c[1][k]) / 2;
            c[3][k] = 0;
        }
        c[2][3] = 255;
        c[3][3] = 0;
    }
    uint32_t idx = get32(b + 4);
    for (int i = 0; i < 16; i++) {
        memcpy(px[i], c[(idx >> (2 * i)) & 3], 4);
    }
}

bool coppermine_xpr_decode(const uint8_t *data, size_t size,
                           CoppermineImage *image)
{
    memset(image, 0, sizeof(*image));
    if (size < 32 || memcmp(data, "XPR0", 4)) {
        return false;
    }
    uint32_t header_size = get32(data + 8);
    uint32_t format = get32(data + 12 + 12);
    uint32_t fmt = (format >> 8) & 0xff;
    uint32_t w = 1u << ((format >> 20) & 15), h = 1u << ((format >> 24) & 15);
    if (w > 1024 || h > 1024 || header_size >= size) {
        return false;
    }
    const uint8_t *p = data + header_size;
    size_t avail = size - header_size;
    uint8_t *rgba = g_malloc0(w * h * 4);
    bool ok = false;
    if (fmt == 0x0C || fmt == 0x0E || fmt == 0x0F) {
        size_t bsize = fmt == 0x0C ? 8 : 16;
        size_t need = (size_t)MAX(1, w / 4) * MAX(1, h / 4) * bsize;
        if (avail >= need && w >= 4 && h >= 4) {
            for (uint32_t by = 0; by < h / 4; by++) {
                for (uint32_t bx = 0; bx < w / 4; bx++) {
                    const uint8_t *b = p + (by * (w / 4) + bx) * bsize;
                    uint8_t px[16][4];
                    decode_color_block(b + (bsize == 16 ? 8 : 0), px, fmt == 0x0C);
                    if (fmt == 0x0E) {         /* DXT3: explicit 4-bit alpha */
                        for (int i = 0; i < 16; i++) {
                            px[i][3] = ((b[i / 2] >> (4 * (i & 1))) & 15) * 17;
                        }
                    } else if (fmt == 0x0F) {  /* DXT5: interpolated alpha */
                        uint8_t a[8] = { b[0], b[1] };
                        for (int k = 2; k < 8; k++) {
                            a[k] = b[0] > b[1]
                                ? ((8 - k) * b[0] + (k - 1) * b[1]) / 7
                                : k < 6 ? ((6 - k) * b[0] + (k - 1) * b[1]) / 5
                                        : k == 6 ? 0 : 255;
                        }
                        uint64_t bits = 0;
                        for (int k = 0; k < 6; k++) {
                            bits |= (uint64_t)b[2 + k] << (8 * k);
                        }
                        for (int i = 0; i < 16; i++) {
                            px[i][3] = a[(bits >> (3 * i)) & 7];
                        }
                    }
                    for (int i = 0; i < 16; i++) {
                        uint32_t x = bx * 4 + (i & 3), y = by * 4 + i / 4;
                        memcpy(rgba + (y * w + x) * 4, px[i], 4);
                    }
                }
            }
            ok = true;
        }
    } else if (fmt == 0x06 && w == h && avail >= (size_t)w * h * 4) {
        /* Swizzled A8R8G8B8: pixel index bits interleave x and y */
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t s = 0;
                for (uint32_t bit = 0; (1u << bit) < w; bit++) {
                    s |= ((x >> bit) & 1) << (2 * bit);
                    s |= ((y >> bit) & 1) << (2 * bit + 1);
                }
                const uint8_t *src = p + s * 4;     /* B G R A */
                uint8_t *dst = rgba + (y * w + x) * 4;
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
                dst[3] = src[3];
            }
        }
        ok = true;
    }
    if (!ok) {
        g_free(rgba);
        return false;
    }
    image->width = w;
    image->height = h;
    image->rgba = rgba;
    return true;
}

/* ------------------------------------------------------------------ test */

/* Test automation: with COPPERMINE_SAVES_TEST=<dir>, a command written to
 * <dir>/saves.req is run on the next frame and its result appended to
 * <dir>/saves.log. Commands: list | import <zip> [replace] |
 * export <title|-> <folder|-> <zip> | delete <title> <folder> */
void coppermine_saves_test_poll(void)
{
    static const char *dir;
    static bool checked;
    if (!checked) {
        checked = true;
        dir = getenv("COPPERMINE_SAVES_TEST");
    }
    if (!dir) {
        return;
    }
    g_autofree char *req = g_strdup_printf("%s/saves.req", dir);
    g_autofree char *cmd = NULL;
    if (!g_file_get_contents(req, &cmd, NULL, NULL)) {
        return;
    }
    remove(req);
    g_autofree char *log_path = g_strdup_printf("%s/saves.log", dir);
    FILE *log = fopen(log_path, "a");
    if (!log) {
        return;
    }
    g_strstrip(cmd);
    char **a = g_strsplit(cmd, " ", -1);
    int n = g_strv_length(a);
    char *error = NULL, *conflict = NULL;
    bool ok = false;
    fprintf(log, "> %s\n", cmd);
    if (n >= 1 && !strcmp(a[0], "list")) {
        CoppermineSaveList l;
        ok = coppermine_saves_read(&l, &error);
        if (ok) {
            fprintf(log, "free %" PRIu64 " total %" PRIu64 "\n", l.free_bytes,
                    l.total_bytes);
            for (int i = 0; i < l.count; i++) {
                CoppermineSaveTitle *t = &l.titles[i];
                fprintf(log, "title %s \"%s\" icon %dx%d saves %d size %" PRIu64 "\n",
                        t->title_id, t->name, t->icon.width, t->icon.height,
                        t->save_count, t->size);
                for (int j = 0; j < t->save_count; j++) {
                    char date[24];
                    coppermine_saves_format_time(t->saves[j].modified, date,
                                                 sizeof(date));
                    fprintf(log, "  save %s \"%s\" size %" PRIu64 " icon %dx%d %s\n",
                            t->saves[j].dir, t->saves[j].name, t->saves[j].size,
                            t->saves[j].icon.width, t->saves[j].icon.height, date);
                }
            }
            coppermine_saves_free(&l);
        }
    } else if (n >= 2 && !strcmp(a[0], "import")) {
        ok = coppermine_saves_import(a[1], n >= 3 && !strcmp(a[2], "replace"),
                                     &conflict, &error);
    } else if (n >= 4 && !strcmp(a[0], "export")) {
        ok = coppermine_saves_export(strcmp(a[1], "-") ? a[1] : NULL,
                                     strcmp(a[2], "-") ? a[2] : NULL, a[3], &error);
    } else if (n >= 3 && !strcmp(a[0], "delete")) {
        ok = coppermine_saves_delete(a[1], a[2], &error);
    } else {
        error = g_strdup("unknown command");
    }
    fprintf(log, "%s%s%s%s\n", ok ? "ok" : "FAILED: ", error ? error : "",
            conflict ? " conflict=" : "", conflict ? conflict : "");
    fclose(log);
    g_free(error);
    g_free(conflict);
    g_strfreev(a);
}
