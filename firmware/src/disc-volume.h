/* SPDX-License-Identifier: GPL-2.0-or-later */
/* How the game disc appears to a title. It is always \Device\CdRom0,
 * because retail titles link D: to that name and open it directly. In
 * virtual mode (an image without security data) the same volume reports
 * itself as a read-only disk, \Device\VirtualXdvdfs0 is an alias for it,
 * and both layouts support read-only drive queries. Pure string and state logic, so it
 * builds and is tested on the host (tests/disc-volume). */
#ifndef FW_DISC_VOLUME_H
#define FW_DISC_VOLUME_H

#include <stdbool.h>
#include <stdint.h>

#define DISC_VOLUME_OPTICAL_DEVICE "\\Device\\CdRom0"
#define DISC_VOLUME_VIRTUAL_DEVICE "\\Device\\VirtualXdvdfs0"

/* FILE_FS_DEVICE_INFORMATION values (Microsoft's public ntddk.h/wdm.h). */
#define DISC_VOLUME_FILE_DEVICE_CD_ROM 0x00000002u
#define DISC_VOLUME_FILE_DEVICE_DISK 0x00000007u
#define DISC_VOLUME_FILE_REMOVABLE_MEDIA 0x00000001u
#define DISC_VOLUME_FILE_READ_ONLY_DEVICE 0x00000002u

/* Choose the mode for the inserted disc. Virtual: the image carries no
 * disc security data, so the volume reports itself as a read-only disk
 * independently of drive query support. */
void disc_volume_set_virtual(bool virtual_volume);
bool disc_volume_is_virtual(void);

/* The device the disc is mounted as (\Device\CdRom0), and its length. */
const char *disc_volume_device(void);
unsigned disc_volume_device_length(void);

/* FileFsDeviceInformation for the mounted volume. */
void disc_volume_device_info(uint32_t *device_type, uint32_t *characteristics);

/* Length of a leading device or drive name in an object name, when it
 * names the mounted volume: the device (or, in virtual mode, its alias),
 * or D: as \??\D:, \DosDevices\D: or D: (only with the D: link in
 * place). The name must end there or continue with a path separator.
 * 0 when it doesn't match. */
unsigned disc_volume_prefix(const char *name, unsigned length, bool drive_link);
unsigned disc_volume_drive_prefix(const char *name, unsigned length);

/* A boot mapping is usable immediately. A title may claim it once.
 * Subsequent creates collide until deletion. Reset on every mount. */
enum disc_link { DISC_UNLINKED, DISC_BOOT_LINK, DISC_TITLE_LINK, DISC_ALIAS_LINK };
bool disc_link_create(enum disc_link *link, const char *target, unsigned length);
bool disc_link_delete(enum disc_link *link);
const char *disc_link_target(enum disc_link link, uint16_t *length);

/* A target a title may link D: to: the device's root (or its alias). */
bool disc_volume_is_link_target(const char *name, unsigned length);

/* A launch path on this disc, as a title writes it in LaunchDataPage
 * ("<device or \??\D:>[\dir...];file.xbe"). Writes the disc path
 * ("dir\file.xbe") to out. The optical device is accepted in either
 * mode, because a title may name it directly. */
bool disc_volume_launch_path(const char *path, char *out, unsigned room);

/* The launch names the Xbox dashboard (xboxdash.xbe or dashupdate.xbe on any device). */
bool disc_volume_is_dashboard(const char *path);

#endif
