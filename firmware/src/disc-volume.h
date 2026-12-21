/* SPDX-License-Identifier: GPL-2.0-or-later */
/* How the game disc appears to a title: as the optical drive
 * \Device\CdRom0, or as a read-only hard-disk volume holding the image's
 * XDVDFS game partition (\Device\VirtualXdvdfs0). Pure string and state
 * logic, so it builds and is tested on the host (tests/disc-volume). */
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
 * disc security data, so the game partition is served as a hard-disk
 * volume and the optical drive reports no media. */
void disc_volume_set_virtual(bool virtual_volume);
bool disc_volume_is_virtual(void);

/* The device the disc is mounted as, and its length. */
const char *disc_volume_device(void);
unsigned disc_volume_device_length(void);

/* FileFsDeviceInformation for the mounted volume. */
void disc_volume_device_info(uint32_t *device_type, uint32_t *characteristics);

/* Length of a leading device or drive name in an object name, when it
 * names the mounted volume: the device, or D: as \??\D:, \DosDevices\D:
 * or D: (the latter only with the D: link in place). The name must end
 * there or continue with a path separator. 0 when it doesn't match. */
unsigned disc_volume_prefix(const char *name, unsigned length, bool drive_link);
unsigned disc_volume_drive_prefix(const char *name, unsigned length);

/* \Device\CdRom0 while the disc is a virtual volume: the optical drive
 * has no media (STATUS_NO_MEDIA_IN_DEVICE). */
bool disc_volume_optical_without_media(const char *name, unsigned length);

/* A target a title may link D: to: the mounted device itself. */
bool disc_volume_is_link_target(const char *name, unsigned length);

/* A launch path on this disc, as a title writes it in LaunchDataPage
 * ("<device or \??\D:>[\dir...];file.xbe"). Writes the disc path
 * ("dir\file.xbe") to out. The optical device is accepted in either
 * mode, because a title may name it directly. */
bool disc_volume_launch_path(const char *path, char *out, unsigned room);

/* The launch names the Xbox dashboard (xboxdash.xbe on any device). */
bool disc_volume_is_dashboard(const char *path);

#endif
