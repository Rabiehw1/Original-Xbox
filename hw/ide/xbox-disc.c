/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "system/block-backend.h"
#include "block/block_int.h"
#include "ide-internal.h"
#include "hw/ide/xbox-disc.h"
#include "qemu/atomic.h"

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

/* Return true only for a readable binary SS file. Redump .dvd names may also
 * refer to text descriptors, which must never be returned as disc metadata. */
static bool load_security_data(IDEState *s)
{
    BlockDriverState *bs = blk_bs(s->blk);
    bdrv_refresh_filename(bs);
    const char *filename = bs->exact_filename;
    if (!filename[0] || path_has_protocol(filename)) {
        return false;
    }
    g_autofree char *dir = g_path_get_dirname(filename);
    g_autofree char *stem = g_path_get_basename(filename);
    char *dot = strrchr(stem, '.');
    if (dot) {
        *dot = 0;
    }
    static const char *const suffixes[] = { ".ss", ".ss.bin", ".dvd" };
    for (size_t i = 0; i < G_N_ELEMENTS(suffixes); ++i) {
        g_autofree char *name = g_strconcat(stem, suffixes[i], NULL);
        g_autofree char *path = g_build_filename(dir, name, NULL);
        FILE *file = qemu_fopen(path, "rb");
        if (!file) {
            if (errno != ENOENT) {
                fprintf(stderr, "DVD: rejected %s (%s)\n", path, strerror(errno));
            }
            continue;
        }
        uint8_t sector[2048];
        size_t size = fread(sector, 1, sizeof(sector), file);
        fclose(file);
        if (size != sizeof(sector) ||
            ((sector[0] >> 4) != 0xd && (sector[0] >> 4) != 0xe)) {
            fprintf(stderr, "DVD: rejected %s (%s)\n", path,
                    size < sizeof(sector) ? "short security sector" : "invalid Xbox book type");
            continue;
        }
        memcpy(s->xbox_security_data, sector, sizeof(s->xbox_security_data));
        fprintf(stderr, "DVD: security data from %s\n", path);
        return true;
    }
    return false;
}

void ide_atapi_media_changed(IDEState *s, bool inserted)
{
    uint64_t blocks = s->nb_sectors >> 2;
    s->xbox_partition_start_lba = 0;
    s->xbox_partition_blocks = blocks;
    s->xbox_game_disc = false;
    s->xbox_security_data_valid = false;
    memset(s->xbox_security_data, 0, sizeof(s->xbox_security_data));
    if (!inserted || !blocks) {
        qatomic_set(&disc_kind, XBOX_DISC_EMPTY);
        return;
    }
    /* XDVDFS volume descriptors: https://xboxdevwiki.net/XDVDFS
     * Redump layout offsets: XboxKit, LibXGD/XGD.cs, XISO_OFFSET
     * https://github.com/Deterous/XboxKit/blob/main/LibXGD/XGD.cs */
    static const struct { const char *name; uint32_t offset; } layouts[] = {
        { "XISO", 0 }, { "XGD1", 0x18300000 }, { "XGD2", 0x0fd90000 },
        { "XGD3", 0x02080000 }, { "XGD2 hybrid", 0x89d80000 }
    };
    static const char magic[] = "MICROSOFT*XBOX*MEDIA";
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
        fprintf(stderr, "DVD: %s, game partition at block %"PRIu64", %"PRIu64" blocks\n",
                layouts[i].name, start, blocks - start);
        /* Security data comes only from the user's own dump beside the
         * image. Without one nothing is synthesized: the firmware mounts
         * the game partition as a read-only hard-disk volume, and READ DVD
         * STRUCTURE for the security sectors fails (hw/ide/atapi.c). */
        s->xbox_security_data_valid = load_security_data(s);
        if (!s->xbox_security_data_valid) {
            fprintf(stderr, "DVD: no security data; the game partition is "
                    "mounted as a hard-disk volume\n");
        }
        qatomic_set(&disc_kind, s->xbox_security_data_valid ?
                    XBOX_DISC_GAME_WITH_SECURITY : XBOX_DISC_GAME);
        return;
    }
    fprintf(stderr, "DVD: not an Xbox game image (no XDVDFS game partition), "
            "%"PRIu64" blocks\n", blocks);
    qatomic_set(&disc_kind, XBOX_DISC_NOT_XBOX);
    note_rejected(s);
}
