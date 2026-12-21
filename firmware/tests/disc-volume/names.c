/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test for src/disc-volume.c: which names reach the mounted game
 * partition in each mode, what the volume reports, and which launch
 * paths stay on the disc.
 * Build and run from firmware/:
 *   cc -Isrc tests/disc-volume/names.c src/disc-volume.c -o names && ./names */
#include "disc-volume.h"
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { if (!(cond)) { \
    printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static unsigned prefix(const char *name, int drive_link)
{
    return disc_volume_prefix(name, (unsigned)strlen(name), drive_link);
}

static int launch(const char *path, const char *expect)
{
    char out[64];
    int ok = disc_volume_launch_path(path, out, sizeof(out));
    if (!expect) {
        return !ok;
    }
    return ok && !strcmp(out, expect);
}

int main(void)
{
    uint32_t type, characteristics;

    /* Optical mode: the console's own layout. */
    disc_volume_set_virtual(0);
    CHECK(!strcmp(disc_volume_device(), "\\Device\\CdRom0"));
    CHECK(disc_volume_device_length() == 14);
    disc_volume_device_info(&type, &characteristics);
    CHECK(type == 2 && characteristics == 3);
    CHECK(prefix("\\Device\\CdRom0\\default.xbe", 0) == 14);
    CHECK(prefix("\\device\\cdrom0", 0) == 14);
    CHECK(prefix("\\Device\\CdRom01\\x", 0) == 0);
    CHECK(prefix("\\Device\\VirtualXdvdfs0\\default.xbe", 1) == 0);
    CHECK(prefix("D:\\media\\a.bik", 1) == 2);
    CHECK(prefix("D:\\media\\a.bik", 0) == 0);
    CHECK(prefix("\\??\\D:\\x", 1) == 6);
    CHECK(!disc_volume_optical_without_media("\\Device\\CdRom0", 14));
    CHECK(disc_volume_is_link_target("\\Device\\CdRom0", 14));
    CHECK(!disc_volume_is_link_target("\\Device\\VirtualXdvdfs0", 22));

    /* Virtual mode: the partition is a read-only hard-disk volume and
     * the optical drive is empty. */
    disc_volume_set_virtual(1);
    CHECK(disc_volume_is_virtual());
    CHECK(!strcmp(disc_volume_device(), "\\Device\\VirtualXdvdfs0"));
    CHECK(disc_volume_device_length() == 22);
    disc_volume_device_info(&type, &characteristics);
    CHECK(type == 0x00000007 && characteristics == 0x00000002);
    CHECK(prefix("\\Device\\VirtualXdvdfs0\\default.xbe", 0) == 22);
    CHECK(prefix("\\DEVICE\\VIRTUALXDVDFS0", 0) == 22);
    CHECK(prefix("\\Device\\CdRom0\\default.xbe", 1) == 0);
    CHECK(prefix("\\DosDevices\\D:/x", 1) == 14);
    CHECK(prefix("d:", 1) == 2);
    CHECK(prefix("d:x", 1) == 0);
    CHECK(disc_volume_optical_without_media("\\Device\\CdRom0", 14));
    CHECK(disc_volume_optical_without_media("\\device\\cdrom0\\x", 16));
    CHECK(!disc_volume_optical_without_media("\\Device\\CdRom1", 14));
    CHECK(disc_volume_is_link_target("\\Device\\VirtualXdvdfs0", 22));
    CHECK(disc_volume_is_link_target("\\Device\\VirtualXdvdfs0\\", 23));
    CHECK(!disc_volume_is_link_target("\\Device\\VirtualXdvdfs0\\media", 28));
    CHECK(!disc_volume_is_link_target("\\Device\\CdRom0", 14));

    /* Launch paths: any spelling of the disc, then directory;file. */
    CHECK(launch("\\Device\\CdRom0;driving.xbe", "driving.xbe"));
    CHECK(launch("\\Device\\VirtualXdvdfs0;second.xbe", "second.xbe"));
    CHECK(launch("\\Device\\VirtualXdvdfs0\\bin;mp.xbe", "bin\\mp.xbe"));
    CHECK(launch("\\??\\D:;default.xbe", "default.xbe"));
    CHECK(launch("\\Device\\Harddisk0\\Partition2;xboxdash.xbe", NULL));
    CHECK(launch("\\Device\\VirtualXdvdfs0", NULL));
    CHECK(launch("\\Device\\VirtualXdvdfs0\\dir\\", NULL));
    CHECK(launch("\\Device\\VirtualXdvdfs01;a.xbe", NULL));

    CHECK(disc_volume_is_dashboard("\\Device\\Harddisk0\\Partition2;xboxdash.xbe"));
    CHECK(disc_volume_is_dashboard("C:\\XBOXDASH.XBE"));
    CHECK(!disc_volume_is_dashboard("\\Device\\CdRom0;dashupdate.xbe"));
    CHECK(!disc_volume_is_dashboard("\\Device\\CdRom0;myxboxdash.xbe"));

    if (failures) {
        printf("disc-volume: %d failures\n", failures);
        return 1;
    }
    printf("disc-volume: ok\n");
    return 0;
}
