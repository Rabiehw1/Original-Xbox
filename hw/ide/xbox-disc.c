/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "system/block-backend.h"
#include "block/block_int.h"
#include "ide-internal.h"
#include "hw/ide/xbox-disc.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"

/* The one Xbox DVD drive's medium, for the host options port and the UI. */
static int disc_kind = XBOX_DISC_EMPTY;
/* A static GMutex needs no initialization (GLib). */
static GMutex rejected_lock;
static bool rejected_pending;
static char rejected_name[1024];

XboxDiscKind xbox_disc_kind(void)
{
    return (XboxDiscKind)qatomic_read(&disc_kind);
}

bool xbox_disc_virtual_volume(XboxDiscKind kind)
{
    return kind == XBOX_DISC_GAME ||
           (kind == XBOX_DISC_XGD1_NO_SS &&
            g_strcmp0(g_getenv("COPPERMINE_XGD1_DVD"), "1") != 0);
}

static void note_rejected(IDEState *s)
{
    BlockDriverState *bs = blk_bs(s->blk);
    const char *filename = bs ? bs->filename : "";
    g_autofree char *base = g_path_get_basename(filename[0] ? filename : "disc image");
    g_mutex_lock(&rejected_lock);
    g_strlcpy(rejected_name, base, sizeof(rejected_name));
    rejected_pending = true;
    g_mutex_unlock(&rejected_lock);
}

bool xbox_disc_take_rejected(char *name, size_t room)
{
    g_mutex_lock(&rejected_lock);
    bool pending = rejected_pending;
    if (pending && room) {
        g_strlcpy(name, rejected_name, room);
    }
    rejected_pending = false;
    g_mutex_unlock(&rejected_lock);
    return pending;
}

/* Only use image-specific companions. Bare SS.bin in a library of games
 * cannot be associated with any one disc. Structural checks do not prove
 * that the dump belongs to this pressing. */
static bool read_companion(const char *dir, const char *stem, const char *suffix,
                           uint8_t *out, size_t length, bool ss)
{
    g_autofree char *name = g_strconcat(stem, suffix, NULL);
    g_autofree char *path = g_build_filename(dir, name, NULL);
    if (!g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        return false;
    }
    FILE *file = qemu_fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "DVD: cannot open %s (%s)\n", path, strerror(errno));
        return false;
    }
    uint8_t sector[2049];
    size_t size = fread(sector, 1, sizeof(sector), file);
    bool ok = !ferror(file) && size == 2048;
    fclose(file);
    if (!ok || (ss && (sector[0] >> 4) != 0xd && (sector[0] >> 4) != 0xe)) {
        fprintf(stderr, "DVD: rejected %s (%s)\n", path,
                ok ? "invalid Xbox book type" : "expected exactly 2048 bytes");
        return false;
    }
    memcpy(out, sector, length);
    fprintf(stderr, "DVD: loaded %s\n", name);
    return true;
}

static void load_companions(IDEState *s)
{
    BlockDriverState *bs = blk_bs(s->blk);
    bdrv_refresh_filename(bs);
    const char *filename = bs->exact_filename;
    if (!filename[0] || path_has_protocol(filename)) {
        return;
    }
    g_autofree char *dir = g_path_get_dirname(filename);
    g_autofree char *stem = g_path_get_basename(filename);
    char *dot = strrchr(stem, '.');
    if (dot) {
        *dot = 0;
    }
    static const char *const suffixes[] = { ".ss", ".ss.bin", ".dvd" };
    for (size_t i = 0; i < G_N_ELEMENTS(suffixes); ++i) {
        if (read_companion(dir, stem, suffixes[i], s->xbox_security_data,
                           sizeof(s->xbox_security_data), true)) {
            s->xbox_security_data_valid = true;
            break;
        }
    }
    s->xbox_pfi_valid = read_companion(dir, stem, ".pfi.bin", s->xbox_pfi,
                                       sizeof(s->xbox_pfi), false);
    s->xbox_dmi_valid = read_companion(dir, stem, ".dmi.bin", s->xbox_dmi,
                                       sizeof(s->xbox_dmi), false);
}

/* XDVDFS volume descriptors: https://xboxdevwiki.net/XDVDFS
 * Redump layout offsets: XboxKit, LibXGD/XGD.cs, XISO_OFFSET
 * https://github.com/Deterous/XboxKit/blob/main/LibXGD/XGD.cs */
static const struct { const char *name; uint32_t offset; } layouts[] = {
    { "XISO", 0 }, { "XGD1", 0x18300000 }, { "XGD2", 0x0fd90000 },
    { "XGD3", 0x02080000 }, { "XGD2 hybrid", 0x89d80000 }
};
static const char magic[] = "MICROSOFT*XBOX*MEDIA";

typedef bool (*DiscRead)(void *source, uint64_t pos, void *out, size_t n);

/* Use the same bounded directory walk at startup and on media changes. */
static bool default_extent(DiscRead read_at, void *source, uint64_t start,
                           uint64_t limit, const uint8_t *descriptor,
                           uint64_t *position, uint32_t *length)
{
    uint64_t root = (uint64_t)ldl_le_p(descriptor + 20) * 2048;
    uint32_t size = ldl_le_p(descriptor + 24);
    uint32_t offset = 0;
    if (root + size > limit) {
        return false;
    }
    for (unsigned depth = 0; depth < 128; depth++) {
        uint8_t entry[14];
        char name[256];
        if (offset + sizeof(entry) > size ||
            !read_at(source, start + root + offset, entry, sizeof(entry))) {
            return false;
        }
        unsigned n = entry[13];
        if (!n || offset + sizeof(entry) + n > size ||
            !read_at(source, start + root + offset + sizeof(entry), name, n) ||
            memchr(name, 0, n)) {
            return false;
        }
        name[n] = 0;
        /* XDVDFS compares upper-case bytes, including punctuation. */
        for (unsigned i = 0; i < n; i++) {
            name[i] = g_ascii_toupper(name[i]);
        }
        int order = strcmp("DEFAULT.XBE", name);
        if (order) {
            offset = lduw_le_p(entry + (order < 0 ? 0 : 2)) * 4;
            if (!offset) {
                return false;
            }
            continue;
        }
        uint64_t pos = (uint64_t)ldl_le_p(entry + 4) * 2048;
        uint32_t bytes = ldl_le_p(entry + 8);
        if ((entry[12] & 0x10) || !bytes || bytes > 64 * 1024 * 1024 ||
            pos + bytes > limit) {
            return false;
        }
        *position = start + pos;
        *length = bytes;
        return true;
    }
    return false;
}

static bool read_image(void *source, uint64_t pos, void *out, size_t n)
{
    FILE *f = source;
#ifdef _WIN32
    int err = _fseeki64(f, pos, SEEK_SET);
#else
    int err = fseeko(f, pos, SEEK_SET);
#endif
    return !err && fread(out, 1, n, f) == n;
}

/* Clock selection precedes block backend creation. Only probe local raw
 * images. A missing or malformed header leaves the default clock alone. */
uint32_t xbox_disc_startup_title(const char *path)
{
    const char *ext = path ? strrchr(path, '.') : NULL;
    GStatBuf st;
    if (!ext || (g_ascii_strcasecmp(ext, ".iso") &&
                 g_ascii_strcasecmp(ext, ".xiso")) ||
        g_stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return 0;
    }
    FILE *f = qemu_fopen(path, "rb");
    if (!f) {
        return 0;
    }
    uint32_t title = 0;
    for (size_t i = 0; i < G_N_ELEMENTS(layouts); i++) {
        uint64_t start = layouts[i].offset, pos;
        uint32_t bytes;
        uint8_t desc[2048], header[0x11c], cert[12];
        if (start + 33 * 2048 > (uint64_t)st.st_size ||
            !read_image(f, start + 32 * 2048, desc, sizeof(desc)) ||
            memcmp(desc, magic, sizeof(magic) - 1) ||
            memcmp(desc + sizeof(desc) - (sizeof(magic) - 1), magic,
                   sizeof(magic) - 1)) {
            continue;
        }
        if (!default_extent(read_image, f, start, st.st_size - start,
                            desc, &pos, &bytes) || bytes < sizeof(header) ||
            !read_image(f, pos, header, sizeof(header)) ||
            memcmp(header, "XBEH", 4)) {
            break;
        }
        /* xbe_header and xbe_certificate in coppermine-xbe.h. */
        uint32_t base = ldl_le_p(header + 0x104);
        uint32_t size = ldl_le_p(header + 0x108);
        uint32_t addr = ldl_le_p(header + 0x118);
        if (addr >= base && size <= bytes && size >= sizeof(cert) &&
            addr - base <= size - sizeof(cert) &&
            read_image(f, pos + (addr - base), cert, sizeof(cert)) &&
            ldl_le_p(cert) >= sizeof(cert) &&
            ldl_le_p(cert) <= size - (addr - base)) {
            title = ldl_le_p(cert + 8);
        }
        break;
    }
    fclose(f);
    return title;
}

static bool read_backend(void *source, uint64_t pos, void *out, size_t n)
{
    return blk_pread(source, pos, n, out, 0) == 0;
}

/* Hash the original extent before the guest loader relocates it. */
static bool log_default_xbe(IDEState *s, const uint8_t *descriptor)
{
    uint64_t pos;
    uint32_t bytes;
    if (!default_extent(read_backend, s->blk, s->xbox_partition_start_lba * 2048,
                        s->xbox_partition_blocks * 2048, descriptor,
                        &pos, &bytes)) {
        return false;
    }
    g_autofree uint8_t *chunk = g_malloc(65536);
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    for (uint32_t done = 0; done < bytes; ) {
        uint32_t count = MIN(bytes - done, 65536u);
        if (blk_pread(s->blk, pos + done, count, chunk, 0)) {
            return false;
        }
        g_checksum_update(sum, chunk, count);
        done += count;
    }
    fprintf(stderr, "DVD: default.xbe bytes=%u SHA-256=%s\n", bytes,
            g_checksum_get_string(sum));
    return true;
}

void ide_atapi_media_changed(IDEState *s, bool inserted)
{
    uint64_t blocks = s->nb_sectors >> 2;
    s->xbox_partition_start_lba = 0;
    s->xbox_partition_blocks = blocks;
    s->xbox_game_disc = false;
    s->xbox_pfi_valid = s->xbox_dmi_valid = false;
    memset(s->xbox_pfi, 0, sizeof(s->xbox_pfi));
    memset(s->xbox_dmi, 0, sizeof(s->xbox_dmi));
    s->xbox_security_data_valid = false;
    memset(s->xbox_security_data, 0, sizeof(s->xbox_security_data));
    if (!inserted || !blocks) {
        qatomic_set(&disc_kind, XBOX_DISC_EMPTY);
        return;
    }
    for (size_t i = 0; i < G_N_ELEMENTS(layouts); ++i) {
        uint64_t start = layouts[i].offset / 2048;
        uint8_t descriptor[2048];
        if (start + 32 >= blocks ||
            blk_pread(s->blk, (start + 32) * 2048, 2048, descriptor, 0) ||
            memcmp(descriptor, magic, sizeof(magic) - 1) ||
            memcmp(descriptor + 2048 - (sizeof(magic) - 1), magic, sizeof(magic) - 1)) {
            continue;
        }
        s->xbox_game_disc = true;
        s->xbox_partition_start_lba = start;
        s->xbox_partition_blocks = blocks - start;
        fprintf(stderr, "DVD: %s, guest block 0 -> image block %"PRIu64", %"PRIu64" blocks\n",
                layouts[i].name, start, blocks - start);
        /* Presentation does not supply missing security data. */
        load_companions(s);
        /* Only load_companions can set the valid bit. Keep media presence
         * separate from metadata availability, as in ATAPI media_present. */
        fprintf(stderr, "[DVD-STATE] layout=%s xbox_game_disc=%u "
                "partition_start_lba=%"PRIu64" media_present=%u "
                "security_companion_loaded=%u security_data_synthesized=0 "
                "xbox_security_data_valid=%u pfi=%u dmi=%u\n",
                layouts[i].name, (unsigned)s->xbox_game_disc, start,
                (unsigned)(!s->tray_open && s->nb_sectors > 0),
                (unsigned)s->xbox_security_data_valid,
                (unsigned)s->xbox_security_data_valid,
                (unsigned)s->xbox_pfi_valid, (unsigned)s->xbox_dmi_valid);
        if (!s->xbox_pfi_valid && blocks > 2295104 && blocks <= 4173824) {
            fprintf(stderr, "DVD: estimated dual-layer OTP geometry "
                    "(%"PRIu64" image blocks, no physical layer map)\n", blocks);
        }
        if (!log_default_xbe(s, descriptor)) {
            fprintf(stderr, "DVD: default.xbe hash unavailable\n");
        }
        XboxDiscKind kind = s->xbox_security_data_valid ?
                            XBOX_DISC_GAME_WITH_SECURITY :
                            layouts[i].offset == 0x18300000 ?
                            XBOX_DISC_XGD1_NO_SS : XBOX_DISC_GAME;
        if (!s->xbox_security_data_valid) {
            fprintf(stderr, "DVD: no security data; game partition presented as %s\n",
                    xbox_disc_virtual_volume(kind) ? "read-only hard-disk volume" :
                    "read-only optical DVD (XGD1 experiment)");
        }
        qatomic_set(&disc_kind, kind);
        return;
    }
    fprintf(stderr, "DVD: not an Xbox game image (no XDVDFS game partition), "
            "%"PRIu64" blocks\n", blocks);
    qatomic_set(&disc_kind, XBOX_DISC_NOT_XBOX);
    note_rejected(s);
}
