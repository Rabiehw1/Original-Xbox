/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "block/block-global-state.h"
#include "firmware/src/xbox-hdd-layout.h"
#include "hw/xbox/hdd_generation.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "system/block-backend-global-state.h"
#include "system/block-backend-io.h"

enum { CLUSTER_SECTORS = 32 };

static int format_partition(BlockBackend *blk, unsigned number)
{
    const struct xbox_hdd_partition *partition = &xbox_hdd_partitions[number];
    int64_t start = (int64_t)partition->start * FATX_SECTOR_SIZE;
    uint8_t sector[FATX_SECTOR_SIZE] = { 0 };

    /*
     * FATX header, FAT[0] reserved, FAT[1] end of chain, empty root.
     * Other sectors of the fresh sparse disk read as zero.
     */
    memcpy(sector, "FATX", 4);
    stl_le_p(sector + 4, number);
    stl_le_p(sector + 8, CLUSTER_SECTORS);
    stl_le_p(sector + 12, 1);
    int ret = blk_pwrite(blk, start, sizeof(sector), sector, 0);
    if (ret < 0) {
        return ret;
    }

    memset(sector, 0, sizeof(sector));
    if (fatx_entry_bytes(partition->sectors, CLUSTER_SECTORS) == 2) {
        stw_le_p(sector, 0xfff8);
        stw_le_p(sector + 2, 0xffff);
    } else {
        stl_le_p(sector, 0xfffffff8);
        stl_le_p(sector + 4, 0xffffffff);
    }
    ret = blk_pwrite(blk, start + FATX_HEADER_SECTORS * FATX_SECTOR_SIZE,
                     sizeof(sector), sector, 0);
    if (ret < 0) {
        return ret;
    }

    uint8_t root[CLUSTER_SECTORS * FATX_SECTOR_SIZE];
    memset(root, 0xff, sizeof(root));
    uint32_t data = fatx_data_start(partition->sectors, CLUSTER_SECTORS);
    return blk_pwrite(blk, start + (int64_t)data * FATX_SECTOR_SIZE,
                      sizeof(root), root, 0);
}

/*
 * Publish only a completely formatted disk. If two instances initialize
 * it together, retain the image that was published first.
 */
static bool install_disk(const char *tmp, const char *path, Error **errp)
{
#ifdef _WIN32
    g_autofree gunichar2 *src = g_utf8_to_utf16(tmp, -1, NULL, NULL, NULL);
    g_autofree gunichar2 *dst = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
    if (!src || !dst) {
        error_setg(errp, "Invalid path for the Coppermine save disk");
        return false;
    }
    if (MoveFileW(src, dst)) {
        return true;
    }
    DWORD err = GetLastError();
    if ((err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) &&
        g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        return true;
    }
    error_setg_win32(errp, err, "Could not install save disk '%s'", path);
#else
    if (link(tmp, path) == 0) {
        return true;
    }
    int err = errno;
    if (err == EEXIST && g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        return true;
    }
    error_setg_errno(errp, err, "Could not install save disk '%s'", path);
#endif
    return false;
}

static bool create_disk(const char *tmp, Error **errp)
{
    uint32_t sectors = 0;
    for (unsigned i = 1; i < XBOX_HDD_PARTITION_COUNT; i++) {
        const struct xbox_hdd_partition *partition = &xbox_hdd_partitions[i];
        sectors = MAX(sectors, partition->start + partition->sectors);
    }

    Error *local_err = NULL;
    bdrv_img_create(tmp, "qcow2", NULL, NULL, NULL,
                    (uint64_t)sectors * FATX_SECTOR_SIZE, 0, true, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return false;
    }

    QDict *options = qdict_new();
    qdict_put_str(options, "driver", "qcow2");
    BlockBackend *blk = blk_new_open(tmp, NULL, options, BDRV_O_RDWR, errp);
    if (!blk) {
        return false;
    }

    int ret = 0;
    for (unsigned i = 1; i < XBOX_HDD_PARTITION_COUNT && ret >= 0; i++) {
        ret = format_partition(blk, i);
    }
    if (ret >= 0) {
        ret = blk_flush(blk);
    }
    blk_unref(blk);
    if (ret < 0) {
        error_setg_errno(errp, -ret,
                         "Could not format the Coppermine save disk");
        return false;
    }
    return true;
}

bool xbox_hdd_prepare(const char *path, Error **errp)
{
    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        return true;
    }

    g_autofree char *tmp = g_strdup_printf("%s.XXXXXX", path);
    int fd = g_mkstemp(tmp);
    if (fd < 0) {
        error_setg_errno(errp, errno, "Could not create save disk '%s'", path);
        return false;
    }
    qemu_close(fd);

    bool ready = create_disk(tmp, errp) && install_disk(tmp, path, errp);
    qemu_unlink(tmp);
    return ready;
}
