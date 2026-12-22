/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Finds the game disc and starts its default.xbe. In Coppermine, an image
 * without disc security data is mounted as a read-only hard-disk volume
 * (disc-volume.h). When the game asks for the Xbox dashboard, which
 * Coppermine doesn't have, Coppermine pauses and offers to restart or quit;
 * elsewhere the firmware says so and starts the game again when A is
 * pressed on a controller. */
#include "ata.h"
#include "console.h"
#include "pad.h"
#include "sched.h"
#include "storage.h"
#include "timer.h"
#include "xbe.h"
#include "xbox-disc-io.h"
#include "xbox-exports.h"
#include "xbox-kernel.h"
#include "xbox-memory.h"
#include "xdvdfs.h"
#include "disc-volume.h"
#include "host-options.h"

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

static unsigned append(char *out, unsigned n, unsigned room, const char *text)
{
    while (*text && n + 1 < room) {
        out[n++] = *text++;
    }
    out[n] = 0;
    return n;
}

/* A fresh press of A: A seen released, then pressed. A button held when
 * the message appears (the game's own confirm) doesn't count. Retries a
 * missing controller every second. Leaves the USB host suspended for the
 * next title, which resets it. */
static void wait_for_a(void)
{
    struct pad_state pad;
    bool released = false;
    uint32_t next_init = timer_ticks();
    for (;;) {
        if (!pad_poll(&pad)) {
            released = false;
            if ((int32_t)(timer_ticks() - next_init) >= 0) {
                if (pad_init() != 0) {
                    next_init = timer_ticks() + TIMER_HZ;
                }
            }
            sched_sleep(16);
            continue;
        }
        if (!(pad.buttons & PAD_A)) {
            released = true;
        } else if (released) {
            break;
        }
        sched_sleep(16);
    }
    /* Let A go before the game starts, so its first screen doesn't take
     * the same press. */
    uint32_t start = timer_ticks();
    while (pad_poll(&pad) && (pad.buttons & PAD_A) &&
           timer_ticks() - start < 3 * TIMER_HZ) {
        sched_sleep(16);
    }
    pad_shutdown();
}

/* After a dashboard request: the message, then A. In Coppermine the
 * report pauses the machine here and its own window takes over. */
static void dashboard_pause(uint32_t reason)
{
    const char *name = xbox_system_dashboard_reason_name(reason);
    uint8_t detail = xbox_disc_last_failure();
    char message[160];
    unsigned n = 0;
    if (reason == 0 && detail == HOST_DISC_CHECK_FAILED) {
        n = append(message, n, sizeof(message),
                   "Disc check failed. The game requested\n"
                   "the Xbox dashboard.\n"
                   "Coppermine does not bypass disc checks\n"
                   "required by the game.\n");
        kprintf("  Disc: startup disc check failed before dashboard request\n");
    } else if (name && reason != 0) {
        n = append(message, n, sizeof(message), "The game asked to open the Xbox dashboard\n(");
        n = append(message, n, sizeof(message), name);
        n = append(message, n, sizeof(message), "), which Coppermine doesn't have.\n");
    } else {
        n = append(message, n, sizeof(message),
                   "The game asked to open the Xbox dashboard,\nwhich Coppermine doesn't have.\n");
    }
    append(message, n, sizeof(message), host_options_present() ?
           "Choose Restart or Quit in Coppermine." : "Press A to restart the game.");
    boot_screen_status(message);
    if (host_options_present()) {
        kprintf("  Disc: the game asked for the Xbox dashboard; Coppermine paused "
                "the console\n");
        host_options_report_dashboard(reason, detail);
    } else {
        kprintf("  Disc: the game asked for the Xbox dashboard; press A to restart it\n");
    }
    wait_for_a();
    kprintf("  Disc: A pressed, restarting the game\n");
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
    kprintf("  Loading game from disc\n");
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
    /* Both presentations keep the device name used by retail titles. */
    bool virtual_volume = host_options_virtual_volume();
#if DISK_NO_MEDIA
    if (virtual_volume) {
        kprintf("  DVD: disk-mode test, direct SCSI returns no media\n");
    }
#endif
    if (host_options_xgd1()) {
        kprintf("  DVD: XGD1 without SS, presentation=%s, %u blocks of %u bytes\n",
                virtual_volume ? "disk" : "optical", blocks, ATAPI_BLOCK_SIZE);
    }
    if (virtual_volume) {
        kprintf("  Disc: no security data; game partition on %s as a read-only "
                "disk volume (D:, alias %s)\n", DISC_VOLUME_OPTICAL_DEVICE,
                DISC_VOLUME_VIRTUAL_DEVICE);
    } else {
        kprintf("  Disc: game partition on %s (optical drive, D:)\n",
                DISC_VOLUME_OPTICAL_DEVICE);
    }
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
    xbox_disc_set_media(blocks, virtual_volume);
    xbox_system_set_image_name("default.xbe");
    bool launched = launch_title(&source, "Disc");
    for (;;) {
        char next[256];
        while (launched && xbox_system_take_disc_relaunch(next, sizeof(next))) {
            xbox_disc_set_media(blocks, virtual_volume);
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
        /* The game asked for the dashboard (Conker: Live & Reloaded's
         * network settings when Xbox Live can't connect). Start it again
         * from default.xbe with no launch data, as after a cold boot. */
        uint32_t reason;
        if (!launched || !xbox_system_take_dashboard_request(&reason)) {
            break;
        }
        dashboard_pause(reason);
        xbox_disc_set_media(blocks, virtual_volume);
        if (xdvdfs_open_default(blocks, &file) != XDVDFS_OK) {
            kprintf("  Disc: default.xbe not found on the disc\n");
            launched = false;
            break;
        }
        source.size = file.size;
        kprintf("  Disc: restarting /default.xbe\n");
        xbox_system_set_image_name("default.xbe");
        launched = launch_title(&source, "Disc");
        if (!launched) {
            xbox_system_finish();
            xbox_exports_restore_boot_screen();
            xbox_memory_finish(0, 0);
        }
    }
    xbox_disc_set_media(0, false);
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
