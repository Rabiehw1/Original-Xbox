/*
 * Block driver for CHD (MAME "Compressed Hunks of Data") disc images.
 *
 * Coppermine reads Xbox discs stored as DVD CHDs (made with
 * "chdman createdvd"): the guest sees the same 2048-byte sectors as the
 * uncompressed .iso. CD CHDs (2352/2448-byte frames) are refused. The image is
 * read-only; decompression is done by libchdr (BSD-3-Clause).
 *
 * Copyright (c) 2026 Coppermine contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "block/block-io.h"
#include "block/block_int.h"
#include "qemu/coroutine.h"
#include "qemu/module.h"
#include "qemu/memalign.h"

#include <libchdr/chd.h>

#define CHD_DVD_SECTOR 2048
/* libchdr keeps recently used hunks: Xbox games seek a lot between files. */
#define CHD_CACHE_BUDGET (32 * 1024 * 1024)

typedef struct BDRVCHDState {
    chd_file *chd;
    BlockDriverState *bs;
    int64_t file_pos;       /* position of libchdr's reads in the .chd file */
    uint32_t hunk_bytes;
    uint64_t hunk_count;
    uint64_t size;          /* bytes the guest sees */
    uint8_t *hunk;          /* the last hunk read */
    int64_t hunk_index;     /* which hunk is in s->hunk, or -1 */
    CoMutex lock;
} BDRVCHDState;

/* libchdr reads the .chd file through these, so they use the block layer. */

static uint64_t GRAPH_RDLOCK chd_file_size(void *opaque)
{
    BDRVCHDState *s = opaque;
    int64_t len = bdrv_getlength(s->bs->file->bs);
    return len < 0 ? (uint64_t)-1 : (uint64_t)len;
}

static size_t GRAPH_RDLOCK chd_file_read(void *buf, size_t size, size_t count,
                                         void *opaque)
{
    BDRVCHDState *s = opaque;
    int64_t len = bdrv_getlength(s->bs->file->bs);
    if (len < 0 || size == 0 || count == 0 || s->file_pos >= len) {
        return 0;
    }
    uint64_t want = (uint64_t)size * count;
    uint64_t have = MIN(want, (uint64_t)(len - s->file_pos));
    size_t whole = have / size;
    if (!whole) {
        return 0;
    }
    if (bdrv_pread(s->bs->file, s->file_pos, whole * size, buf, 0) < 0) {
        return 0;
    }
    s->file_pos += whole * size;
    return whole;
}

static int GRAPH_RDLOCK chd_file_seek(void *opaque, int64_t offset, int whence)
{
    BDRVCHDState *s = opaque;
    int64_t base = 0;
    if (whence == SEEK_CUR) {
        base = s->file_pos;
    } else if (whence == SEEK_END) {
        base = bdrv_getlength(s->bs->file->bs);
        if (base < 0) {
            return -1;
        }
    } else if (whence != SEEK_SET) {
        return -1;
    }
    if (base + offset < 0) {
        return -1;
    }
    s->file_pos = base + offset;
    return 0;
}

static int chd_file_close(void *opaque)
{
    return 0; /* the block layer owns the file */
}

static const core_file_callbacks chd_callbacks = {
    .fsize = chd_file_size,
    .fread = chd_file_read,
    .fclose = chd_file_close,
    .fseek = chd_file_seek,
};

static int chd_probe(const uint8_t *buf, int buf_size, const char *filename)
{
    if (buf_size >= 8 && !memcmp(buf, "MComprHD", 8)) {
        return 100;
    }
    return 0;
}

static bool chd_is_cd(chd_file *chd)
{
    static const uint32_t cd_tags[] = {
        CDROM_TRACK_METADATA_TAG, CDROM_TRACK_METADATA2_TAG,
        CDROM_OLD_METADATA_TAG, GDROM_TRACK_METADATA_TAG,
    };
    char text[256];
    for (size_t i = 0; i < G_N_ELEMENTS(cd_tags); i++) {
        if (chd_get_metadata(chd, cd_tags[i], 0, text, sizeof(text), NULL, NULL,
                             NULL) == CHDERR_NONE) {
            return true;
        }
    }
    return false;
}

static int qchd_open(BlockDriverState *bs, QDict *options, int flags,
                    Error **errp)
{
    BDRVCHDState *s = bs->opaque;
    int ret;

    GLOBAL_STATE_CODE();

    bdrv_graph_rdlock_main_loop();
    ret = bdrv_apply_auto_read_only(bs, NULL, errp);
    bdrv_graph_rdunlock_main_loop();
    if (ret < 0) {
        return ret;
    }

    ret = bdrv_open_file_child(NULL, options, "file", bs, errp);
    if (ret < 0) {
        return ret;
    }

    GRAPH_RDLOCK_GUARD_MAINLOOP();

    s->bs = bs;
    s->file_pos = 0;
    s->hunk_index = -1;
    chd_error err = chd_open_core_file_callbacks(&chd_callbacks, s, CHD_OPEN_READ,
                                                 NULL, &s->chd);
    if (err != CHDERR_NONE) {
        error_setg(errp, "Could not read the CHD image: %s", chd_error_string(err));
        s->chd = NULL;
        return -EINVAL;
    }

    const chd_header *header = chd_get_header(s->chd);
    if (chd_is_cd(s->chd)) {
        error_setg(errp, "This CHD holds a CD image. Xbox games need a DVD CHD "
                   "(made with \"chdman createdvd\")");
        ret = -ENOTSUP;
        goto fail;
    }
    if (!header->hunkbytes || header->hunkbytes % CHD_DVD_SECTOR ||
        (header->unitbytes && header->unitbytes != CHD_DVD_SECTOR) ||
        header->logicalbytes % CHD_DVD_SECTOR) {
        error_setg(errp, "This CHD is not a DVD image with 2048-byte sectors "
                   "(hunk %u bytes, unit %u bytes)", header->hunkbytes,
                   header->unitbytes);
        ret = -ENOTSUP;
        goto fail;
    }
    if (header->flags & CHDFLAGS_HAS_PARENT) {
        error_setg(errp, "CHD images that depend on a parent image are not supported");
        ret = -ENOTSUP;
        goto fail;
    }

    s->hunk_bytes = header->hunkbytes;
    s->hunk_count = header->totalhunks;
    s->size = header->logicalbytes;
    s->hunk = qemu_try_blockalign(bs->file->bs, s->hunk_bytes);
    if (!s->hunk) {
        ret = -ENOMEM;
        goto fail;
    }
    chd_set_cache_budget(s->chd, CHD_CACHE_BUDGET);
    bs->total_sectors = DIV_ROUND_UP(s->size, BDRV_SECTOR_SIZE);
    qemu_co_mutex_init(&s->lock);
    return 0;

fail:
    chd_close(s->chd);
    s->chd = NULL;
    return ret;
}

static void chd_refresh_limits(BlockDriverState *bs, Error **errp)
{
    bs->bl.request_alignment = BDRV_SECTOR_SIZE;
}

static int coroutine_fn GRAPH_RDLOCK
chd_co_preadv(BlockDriverState *bs, int64_t offset, int64_t bytes,
              QEMUIOVector *qiov, BdrvRequestFlags flags)
{
    BDRVCHDState *s = bs->opaque;
    int64_t done = 0;
    int ret = 0;

    qemu_co_mutex_lock(&s->lock);
    while (done < bytes) {
        uint64_t pos = offset + done;
        int64_t chunk;
        if (pos >= s->size) {
            /* past the end of the image: the last sector's padding */
            chunk = bytes - done;
            qemu_iovec_memset(qiov, done, 0, chunk);
            done += chunk;
            continue;
        }
        uint64_t index = pos / s->hunk_bytes;
        uint32_t within = pos % s->hunk_bytes;
        if (index >= s->hunk_count) {
            ret = -EIO;
            break;
        }
        if ((int64_t)index != s->hunk_index) {
            chd_error err = chd_read(s->chd, index, s->hunk);
            if (err != CHDERR_NONE) {
                s->hunk_index = -1;
                ret = -EIO;
                break;
            }
            s->hunk_index = index;
        }
        chunk = MIN(bytes - done, (int64_t)(s->hunk_bytes - within));
        chunk = MIN(chunk, (int64_t)(s->size - pos));
        qemu_iovec_from_buf(qiov, done, s->hunk + within, chunk);
        done += chunk;
    }
    qemu_co_mutex_unlock(&s->lock);
    return ret;
}

static void qchd_close(BlockDriverState *bs)
{
    BDRVCHDState *s = bs->opaque;
    if (s->chd) {
        chd_close(s->chd);
        s->chd = NULL;
    }
    qemu_vfree(s->hunk);
    s->hunk = NULL;
}

static BlockDriver bdrv_chd = {
    .format_name          = "chd",
    .instance_size        = sizeof(BDRVCHDState),
    .bdrv_probe           = chd_probe,
    .bdrv_open            = qchd_open,
    .bdrv_refresh_limits  = chd_refresh_limits,
    .bdrv_child_perm      = bdrv_default_perms,
    .bdrv_co_preadv       = chd_co_preadv,
    .bdrv_close           = qchd_close,
    .is_format            = true,
};

static void bdrv_chd_init(void)
{
    bdrv_register(&bdrv_chd);
}

block_init(bdrv_chd_init);
