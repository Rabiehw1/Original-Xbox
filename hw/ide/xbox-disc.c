/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "system/block-backend.h"
#include "block/block_int.h"
#include "ide-internal.h"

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
    memset(s->xbox_security_data, 0, sizeof(s->xbox_security_data));
    if (!inserted || !blocks) {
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
        if (!load_security_data(s)) {
            /* https://xboxdevwiki.net/Xbox_Game_Disc#Security_Sectors_.28SS.bin.29
             * XGD1 physical format, big-endian start, end and layer-zero end.
             * SS offsets 768/769 are the version and number of challenges.
             * Unknown fields, challenge contents and signatures stay zero. */
            static const uint8_t xgd1_physical[] = {
                0xd1, 0x0f, 0x31, 0x10, 0, 6, 6, 0,
                0, 0xf9, 0xf9, 0xff, 0, 0x20, 0x33, 0xaf
            };
            memcpy(s->xbox_security_data, xgd1_physical, sizeof(xgd1_physical));
            s->xbox_security_data[768] = 1;
            s->xbox_security_data[769] = 23;
            fprintf(stderr, "DVD: security data synthesized (XGD1 geometry for %s)\n",
                    layouts[i].name);
        }
        return;
    }
    fprintf(stderr, "DVD: ordinary optical medium, %"PRIu64" blocks, no Xbox security data\n",
            blocks);
}
