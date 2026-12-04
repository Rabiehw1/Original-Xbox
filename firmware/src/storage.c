/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Finds the game disc and starts its default.xbe. */
#include "ata.h"
#include "console.h"
#include "sched.h"
#include "storage.h"
#include "timer.h"
#include "xbe.h"
#include "xbox-disc-io.h"
#include "xbox-exports.h"
#include "xbox-kernel.h"
#include "xbox-memory.h"
#include "xdvdfs.h"

static bool launch_title(const struct xbe_source *source, const char *media)
{
    uint32_t exit_code;
    enum xbe_result result = xbe_launch(source, &exit_code);
    if (result != XBE_OK) {
        kprintf("  %s FAIL: XBE: %s\n", media, xbe_result_string(result));
        return false;
    } else if (exit_code != 0) {
        kprintf("  %s: title exited with %u\n", media, exit_code);
    } else {
        kprintf("  %s: title exited\n", media);
    }
    return true;
}

static bool boot_disc(void)
{
    uint32_t blocks;
    enum ata_result ata = atapi_capacity(&blocks);
    for (unsigned retry = 0; retry < 2 &&
         (ata == ATA_IO_ERROR || ata == ATA_TIMEOUT); retry++) {
        sleep_ms(250);
        ata = atapi_capacity(&blocks);
    }
    if (ata != ATA_OK) {
        if (ata != ATA_ABSENT) {
            kprintf("  Disc: ATAPI probe failed (%s)\n", ata_result_string(ata));
            boot_screen_status("Could not read the disc");
        } else {
            boot_screen_status("No disc inserted");
        }
        return false;
    }
    boot_screen_status("Loading game from disc");
    kprintf("  ATAPI DVD: %u blocks (read-only PIO)\n", blocks);
    struct xdvdfs_file file;
    enum xdvdfs_result status = xdvdfs_open_default(blocks, &file);
    if (status != XDVDFS_OK) {
        const char *reason = status == XDVDFS_IO ? "disc read error" :
                             status == XDVDFS_UNRECOGNIZED_VOLUME ? "no XDVDFS volume" :
                             status == XDVDFS_FORMAT ? "invalid XDVDFS image" :
                             "no root default.xbe";
        kprintf("  Disc: %s\n", reason);
        boot_screen_status("Could not start the disc");
        return false;
    }
    kprintf("  XDVDFS PASS: opened /default.xbe (%u bytes)\n", file.size);
    /* Disc titles use the hard disk for saves and caches, so find it too.
     * A title without one still runs; its hard disk opens then fail. */
    enum ata_result hdd = ata_init();
    if (hdd == ATA_OK) {
        kprintf("  ATA primary HDD: %u sectors (read/write PIO)\n",
                ata_sector_count());
    } else {
        kprintf("  ATA primary HDD: %s\n", ata_result_string(hdd));
    }
    struct xbe_source source = {file.size, &file, xdvdfs_read};
    xbox_disc_set_media(blocks);
    xbox_system_set_image_name("default.xbe");
    bool launched = launch_title(&source, "Disc");
    char next[256];
    while (launched && xbox_system_take_disc_relaunch(next, sizeof(next))) {
        xbox_disc_set_media(blocks);
        unsigned length = 0;
        while (next[length]) {
            length++;
        }
        /* A title may hand over to another executable on its disc (007:
         * Everything or Nothing runs its driving missions in driving.xbe). */
        enum xdvdfs_result found = xdvdfs_open(blocks, next, length, &file);
        if (found != XDVDFS_OK) {
            kprintf("  Disc: %s not found on the disc\n", next);
            launched = false;
        } else {
            source.size = file.size;
            kprintf("  Disc: launching /%s with preserved launch data\n", next);
            xbox_system_set_image_name(next);
            launched = launch_title(&source, "Disc");
        }
        if (!launched) {
            xbox_system_finish();
            xbox_exports_restore_boot_screen();
            xbox_memory_finish(0, 0);
        }
    }
    xbox_disc_set_media(0);
    boot_screen_status(launched ? "Game ended" : "Could not start the game");
    return true;
}

static void disc_loader(void *arg)
{
    (void)arg;
    if (!boot_disc()) {
        kprintf("  No game disc: insert one and restart\n");
    }
}

bool storage_start(void)
{
    return sched_create(disc_loader, 0) == 0;
}
