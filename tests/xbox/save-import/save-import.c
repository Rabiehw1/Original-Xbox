/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test for Coppermine's save import (ui/coppermine-save-import.c):
 * the ZIP reader against truncated, oversized and inconsistent archives,
 * unsafe entry paths, and the staged write onto an in-memory FATX volume,
 * including a single failed disk write at every point of an import.
 *
 *   cc -std=gnu11 -O1 -g -fsanitize=address,undefined \
 *      save-import.c ../../../ui/coppermine-save-import.c \
 *      ../../../firmware/src/fatx.c \
 *      $(pkg-config --cflags --libs glib-2.0 zlib) -o save-import
 *   ./save-import
 */
#include "../../../ui/coppermine-save-import.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

/* ------------------------------------------------------------ ZIP writer */

typedef struct Entry {
    const char *name;
    const char *data;
    size_t size;
    int deflate;
} Entry;

static void put16(GByteArray *b, uint32_t v)
{
    uint8_t x[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    g_byte_array_append(b, x, 2);
}

static void put32(GByteArray *b, uint32_t v)
{
    uint8_t x[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 24) };
    g_byte_array_append(b, x, 4);
}

static void set32(GByteArray *b, size_t at, uint32_t v)
{
    b->data[at] = (uint8_t)v;
    b->data[at + 1] = (uint8_t)(v >> 8);
    b->data[at + 2] = (uint8_t)(v >> 16);
    b->data[at + 3] = (uint8_t)(v >> 24);
}

static void set16(GByteArray *b, size_t at, uint32_t v)
{
    b->data[at] = (uint8_t)v;
    b->data[at + 1] = (uint8_t)(v >> 8);
}

/* Central directory offset is returned in *cd_at, the EOCD offset in *eocd_at. */
static GByteArray *make_zip(const Entry *e, int count, size_t *cd_at,
                            size_t *eocd_at)
{
    GByteArray *b = g_byte_array_new();
    uint32_t *offsets = calloc(count, sizeof(uint32_t));
    uint32_t *csizes = calloc(count, sizeof(uint32_t));
    uint8_t **cdata = calloc(count, sizeof(uint8_t *));
    for (int i = 0; i < count; i++) {
        uLong bound = compressBound(e[i].size) + 16;
        cdata[i] = malloc(bound);
        if (e[i].deflate) {
            z_stream s = { 0 };
            deflateInit2(&s, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
            s.next_in = (Bytef *)e[i].data;
            s.avail_in = e[i].size;
            s.next_out = cdata[i];
            s.avail_out = bound;
            deflate(&s, Z_FINISH);
            csizes[i] = s.total_out;
            deflateEnd(&s);
        } else {
            memcpy(cdata[i], e[i].data, e[i].size);
            csizes[i] = e[i].size;
        }
        offsets[i] = b->len;
        uint32_t crc = crc32(0, (const Bytef *)e[i].data, e[i].size);
        put32(b, 0x04034b50); put16(b, 20); put16(b, 0);
        put16(b, e[i].deflate ? 8 : 0); put16(b, 0); put16(b, 0x21);
        put32(b, crc); put32(b, csizes[i]); put32(b, e[i].size);
        put16(b, strlen(e[i].name)); put16(b, 0);
        g_byte_array_append(b, (const uint8_t *)e[i].name, strlen(e[i].name));
        g_byte_array_append(b, cdata[i], csizes[i]);
    }
    size_t cd = b->len;
    for (int i = 0; i < count; i++) {
        uint32_t crc = crc32(0, (const Bytef *)e[i].data, e[i].size);
        put32(b, 0x02014b50); put16(b, 20); put16(b, 20); put16(b, 0);
        put16(b, e[i].deflate ? 8 : 0); put16(b, 0); put16(b, 0x21);
        put32(b, crc); put32(b, csizes[i]); put32(b, e[i].size);
        put16(b, strlen(e[i].name)); put16(b, 0); put16(b, 0);
        put16(b, 0); put16(b, 0); put32(b, 0); put32(b, offsets[i]);
        g_byte_array_append(b, (const uint8_t *)e[i].name, strlen(e[i].name));
        free(cdata[i]);
    }
    size_t eocd = b->len;
    put32(b, 0x06054b50); put16(b, 0); put16(b, 0);
    put16(b, count); put16(b, count);
    put32(b, eocd - cd); put32(b, cd); put16(b, 0);
    free(offsets); free(csizes); free(cdata);
    if (cd_at) *cd_at = cd;
    if (eocd_at) *eocd_at = eocd;
    return b;
}

static GArray *read_zip(GByteArray *b, char **error)
{
    *error = NULL;
    return cm_zip_read(b->data, b->len, error);
}

static void expect_rejected(GByteArray *b, const char *what)
{
    char *error;
    GArray *files = read_zip(b, &error);
    if (files) {
        fprintf(stderr, "accepted a bad archive: %s\n", what);
        exit(1);
    }
    assert(error && error[0]);
    g_free(error);
}

/* ------------------------------------------------------- in-memory disk */

enum { SECTORS = 32768, SPC = 32 };
static uint8_t *image;
static long writes, fail_at = -1;

static int read_sector(void *context, uint32_t lba, void *out)
{
    (void)context;
    assert(lba < SECTORS);
    memcpy(out, image + (size_t)lba * FATX_SECTOR_SIZE, FATX_SECTOR_SIZE);
    return 0;
}

static int write_sectors(void *context, uint32_t lba, uint32_t count,
                         const void *in)
{
    (void)context;
    assert(lba < SECTORS && count <= SECTORS - lba);
    if (writes++ == fail_at) {
        return -1;
    }
    memcpy(image + (size_t)lba * FATX_SECTOR_SIZE, in,
           (size_t)count * FATX_SECTOR_SIZE);
    return 0;
}

static void format_volume(void)
{
    memset(image, 0, (size_t)SECTORS * FATX_SECTOR_SIZE);
    memcpy(image, "FATX", 4);
    image[8] = SPC;
    image[12] = 1;              /* root directory in cluster 1 */
    uint32_t data = fatx_data_start(SECTORS, SPC);
    uint8_t *fat = image + FATX_HEADER_SECTORS * FATX_SECTOR_SIZE;
    fat[0] = 0xf8; fat[1] = 0xff;   /* media */
    fat[2] = 0xff; fat[3] = 0xff;   /* cluster 1: end of chain */
    memset(image + (size_t)data * FATX_SECTOR_SIZE, 0xff,
           SPC * FATX_SECTOR_SIZE);
}

static struct fatx_volume mount(void)
{
    struct fatx_volume v;
    int r = fatx_mount_rw(&v, SECTORS, read_sector, write_sectors, NULL);
    assert(r == FATX_OK);
    return v;
}

static char *read_file(struct fatx_volume *v, const char *path)
{
    struct fatx_entry e;
    if (fatx_lookup(v, path, strlen(path), &e) != FATX_OK) {
        return NULL;
    }
    char *out = g_malloc0(e.size + 1);
    assert(fatx_read_entry(v, &e, 0, out, e.size) == FATX_OK);
    return out;
}

static int exists(struct fatx_volume *v, const char *path)
{
    struct fatx_entry e;
    return fatx_lookup(v, path, strlen(path), &e) == FATX_OK;
}

/* No working folder of an import is left in the title folder. */
static int leftovers(struct fatx_volume *v, const char *title_path)
{
    struct fatx_entry dir, e;
    if (fatx_lookup(v, title_path, strlen(title_path), &dir) != FATX_OK) {
        return 0;
    }
    uint32_t index = 0, length;
    char name[FATX_NAME_MAX];
    int found = 0;
    while (fatx_next_entry(v, &dir, &index, name, &length, &e) == FATX_OK) {
        if (length >= 3 && !memcmp(name, "~cm", 3)) {
            found++;
        }
    }
    return found;
}

static int import(struct fatx_volume *v, GByteArray *zip)
{
    char *error;
    GArray *files = read_zip(zip, &error);
    assert(files);
    int r = cm_saves_import_volume(v, files, 0x5a210000);
    cm_zip_files_free(files);
    return r;
}

/* ------------------------------------------------------------------ tests */

static const char big_text[] =
    "Line after line of save data, compressible and long enough to deflate. "
    "Line after line of save data, compressible and long enough to deflate. "
    "Line after line of save data, compressible and long enough to deflate. ";

static void test_reader(void)
{
    Entry good[] = {
        { "UDATA/4c410015/TitleMeta.xbx", "TitleName=Test", 14, 0 },
        { "UDATA/4c410015/SAVE01/save.dat", big_text, sizeof(big_text) - 1, 1 },
        { "UDATA/4c410015/SAVE01/SaveMeta.xbx", "Name=Slot 1", 11, 0 },
    };
    size_t cd, eocd;
    GByteArray *zip = make_zip(good, 3, &cd, &eocd);
    char *error;
    GArray *files = read_zip(zip, &error);
    assert(files && files->len == 3);
    CmZipFile *f = &g_array_index(files, CmZipFile, 1);
    assert(f->size == sizeof(big_text) - 1 && !memcmp(f->data, big_text, f->size));
    cm_zip_files_free(files);

    /* Every truncation is rejected without reading past the end. */
    for (size_t n = 0; n < zip->len; n++) {
        GByteArray *t = g_byte_array_new();
        g_byte_array_append(t, zip->data, n);
        char *e2;
        GArray *got = read_zip(t, &e2);
        assert(!got && e2);
        g_free(e2);
        g_byte_array_free(t, true);
    }

    /* Inconsistent and oversized fields, one at a time. */
    struct { size_t at; uint32_t value; int wide; const char *what; } bad[] = {
        { eocd + 16, 0xfffffff0u, 1, "central directory far past the end" },
        { eocd + 16, (uint32_t)eocd, 1, "central directory over the EOCD" },
        { eocd + 12, 0xffffffffu, 1, "ZIP64 directory size" },
        { eocd + 10, 5000, 0, "too many entries (both counts)" },
        { eocd + 8, 2, 0, "entry counts disagree" },
        { eocd + 4, 1, 0, "multi-disk archive" },
        { cd + 42, 0xfffffff0u, 1, "local header offset past the end" },
        { cd + 42, (uint32_t)cd, 1, "local header inside the directory" },
        { cd + 20, 0x7fffffffu, 1, "compressed size past the end" },
        { cd + 24, CM_ZIP_MAX_FILE + 1, 1, "file larger than the limit" },
        { cd + 24, 0xffffffffu, 1, "ZIP64 file size" },
        { cd + 28, 0xffff, 0, "name runs past the directory" },
        { cd + 30, 0xffff, 0, "extra field runs past the directory" },
        { cd + 8, 1, 0, "encrypted entry" },
        { cd + 10, 12, 0, "unknown compression method" },
        { cd + 16, 0x12345678u, 1, "wrong CRC" },
        { cd + 24, 3, 1, "expanded size smaller than the data" },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        GByteArray *t = g_byte_array_new();
        g_byte_array_append(t, zip->data, zip->len);
        if (bad[i].wide) {
            set32(t, bad[i].at, bad[i].value);
        } else {
            set16(t, bad[i].at, bad[i].value);
        }
        if (bad[i].at == eocd + 10) {
            set16(t, eocd + 8, bad[i].value);
        }
        expect_rejected(t, bad[i].what);
        g_byte_array_free(t, true);
    }

    /* The same file twice, in different case. */
    Entry dup[] = {
        { "UDATA/4c410015/SAVE01/a.dat", "1", 1, 0 },
        { "UDATA/4c410015/save01/A.DAT", "2", 1, 0 },
    };
    GByteArray *d = make_zip(dup, 2, NULL, NULL);
    expect_rejected(d, "duplicate entry");
    g_byte_array_free(d, true);

    /* Total expanded size over the limit, each file under it: declared
     * sizes only, so the reader must stop before inflating. */
    Entry many[5];
    for (int i = 0; i < 5; i++) {
        many[i] = (Entry){ g_strdup_printf("UDATA/4c410015/S/f%d", i), "x", 1, 0 };
    }
    GByteArray *m = make_zip(many, 5, &cd, &eocd);
    for (int i = 0; i < 5; i++) {
        size_t at = cd;
        for (int j = 0; j < i; j++) {
            at += 46 + strlen(many[j].name);
        }
        set32(m, at + 24, CM_ZIP_MAX_FILE);
    }
    for (int i = 0; i < 5; i++) {
        g_free((char *)many[i].name);
    }
    expect_rejected(m, "total expanded size over the limit");
    g_byte_array_free(m, true);

    /* Random damage must never crash or read out of bounds. */
    srand(1);
    for (int round = 0; round < 20000; round++) {
        GByteArray *t = g_byte_array_new();
        g_byte_array_append(t, zip->data, zip->len);
        for (int k = 0; k < 1 + round % 4; k++) {
            t->data[rand() % t->len] = (uint8_t)rand();
        }
        char *e2;
        GArray *got = read_zip(t, &e2);
        cm_zip_files_free(got);
        g_free(e2);
        g_byte_array_free(t, true);
    }
    g_byte_array_free(zip, true);
}

static void test_paths(void)
{
    struct { const char *path; int kind; } cases[] = {
        { "UDATA/4c410015/SAVE01/save.dat", 1 },
        { "4c410015/TitleMeta.xbx", 1 },
        { "readme.txt", 0 },
        { "docs/notes.txt", 0 },
        { "../4c410015/SAVE01/x", -1 },
        { "UDATA/4c410015/../../x", -1 },
        { "UDATA/4c410015/SAVE01/./x", -1 },
        { "/UDATA/4c410015/SAVE01/x", -1 },
        { "C:/UDATA/4c410015/SAVE01/x", -1 },
        { "UDATA//4c410015/SAVE01/x", -1 },
        { "UDATA/4c410015/SAVE01/a-name-that-is-longer-than-forty-two-chars.bin", -1 },
        { "UDATA/4c410015/SAVE01/bad?name", -1 },
        { "UDATA/4c410015/a/b/c/d/e/f/g/h/i/j", -1 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char **parts;
        int n;
        int kind = cm_save_path(cases[i].path, &parts, &n);
        if (kind != cases[i].kind) {
            fprintf(stderr, "%s: %d, expected %d\n", cases[i].path, kind, cases[i].kind);
            exit(1);
        }
        g_strfreev(parts);
    }
}

static void test_import(void)
{
    image = calloc(SECTORS, FATX_SECTOR_SIZE);
    format_volume();
    struct fatx_volume v = mount();

    Entry first[] = {
        { "UDATA/4c410015/TitleMeta.xbx", "TitleName=Test", 14, 0 },
        { "UDATA/4c410015/SAVE01/save.dat", "old save", 8, 0 },
        { "UDATA/4c410015/SAVE01/sub/extra.dat", "old extra", 9, 0 },
    };
    GByteArray *zip1 = make_zip(first, 3, NULL, NULL);
    assert(import(&v, zip1) == FATX_OK);
    char *got = read_file(&v, "UDATA/4c410015/SAVE01/save.dat");
    assert(got && !strcmp(got, "old save"));
    g_free(got);
    assert(leftovers(&v, "UDATA/4c410015") == 0);

    /* A replacement: new files, and old files the ZIP doesn't have go. */
    Entry second[] = {
        { "UDATA/4c410015/TitleMeta.xbx", "TitleName=Changed", 17, 0 },
        { "UDATA/4c410015/SAVE01/save.dat", big_text, sizeof(big_text) - 1, 1 },
        { "UDATA/4c410015/SAVE02/other.dat", "second slot", 11, 0 },
        { "UDATA/4d530001/SAVE01/save.dat", "another game", 12, 0 },
    };
    GByteArray *zip2 = make_zip(second, 4, NULL, NULL);
    uint8_t *before = malloc((size_t)SECTORS * FATX_SECTOR_SIZE);
    memcpy(before, image, (size_t)SECTORS * FATX_SECTOR_SIZE);

    /* Fail exactly one disk write at every point of the import. */
    long total_writes;
    writes = 0; fail_at = -1;
    assert(import(&v, zip2) == FATX_OK);
    total_writes = writes;
    int checked = 0;
    for (long n = 0; n < total_writes; n++) {
        memcpy(image, before, (size_t)SECTORS * FATX_SECTOR_SIZE);
        v = mount();
        writes = 0;
        fail_at = n;
        int r = import(&v, zip2);
        fail_at = -1;
        v = mount();
        got = read_file(&v, "UDATA/4c410015/SAVE01/save.dat");
        assert(got);
        if (r == FATX_OK) {
            /* Only a failed clean-up after the swap may still succeed. */
            assert(!strcmp(got, big_text));
        } else {
            assert(!strcmp(got, "old save"));
            char *extra = read_file(&v, "UDATA/4c410015/SAVE01/sub/extra.dat");
            assert(extra && !strcmp(extra, "old extra"));
            g_free(extra);
            assert(!exists(&v, "UDATA/4c410015/SAVE02"));
            char *meta = read_file(&v, "UDATA/4c410015/TitleMeta.xbx");
            assert(meta && !strcmp(meta, "TitleName=Test"));
            g_free(meta);
            checked++;
        }
        g_free(got);
    }
    assert(checked > 0);

    /* The clean run: everything replaced, title files kept, nothing left. */
    memcpy(image, before, (size_t)SECTORS * FATX_SECTOR_SIZE);
    v = mount();
    assert(import(&v, zip2) == FATX_OK);
    got = read_file(&v, "UDATA/4c410015/SAVE01/save.dat");
    assert(got && !strcmp(got, big_text));
    g_free(got);
    assert(!exists(&v, "UDATA/4c410015/SAVE01/sub"));
    got = read_file(&v, "UDATA/4c410015/TitleMeta.xbx");
    assert(got && !strcmp(got, "TitleName=Test"));     /* only added if missing */
    g_free(got);
    got = read_file(&v, "UDATA/4d530001/SAVE01/save.dat");
    assert(got && !strcmp(got, "another game"));
    g_free(got);
    assert(leftovers(&v, "UDATA/4c410015") == 0);
    assert(leftovers(&v, "UDATA/4d530001") == 0);
    printf("import: %ld write points, %d rolled back cleanly\n", total_writes, checked);

    free(before);
    g_byte_array_free(zip1, true);
    g_byte_array_free(zip2, true);
    free(image);
}

int main(void)
{
    test_reader();
    test_paths();
    test_import();
    printf("save-import: all tests passed\n");
    return 0;
}
