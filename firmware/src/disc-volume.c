/* SPDX-License-Identifier: GPL-2.0-or-later */
/* See disc-volume.h. Original code. */
#include "disc-volume.h"

static bool virtual_mode;

static const char optical[] = DISC_VOLUME_OPTICAL_DEVICE;
static const char virtual_device[] = DISC_VOLUME_VIRTUAL_DEVICE;

void disc_volume_set_virtual(bool virtual_volume)
{
    virtual_mode = virtual_volume;
}

bool disc_volume_is_virtual(void)
{
    return virtual_mode;
}

/* Retail titles link D: to \Device\CdRom0 by name whatever
 * XeImageFileName says, and open it directly at start-up, so the volume
 * keeps that name in both modes. In virtual mode it reports itself as a
 * read-only disk, and \Device\VirtualXdvdfs0 also reaches it. */
const char *disc_volume_device(void)
{
    return optical;
}

unsigned disc_volume_device_length(void)
{
    return sizeof(optical) - 1;
}

void disc_volume_device_info(uint32_t *device_type, uint32_t *characteristics)
{
    if (virtual_mode) {
        *device_type = DISC_VOLUME_FILE_DEVICE_DISK;
        *characteristics = DISC_VOLUME_FILE_READ_ONLY_DEVICE;
    } else {
        *device_type = DISC_VOLUME_FILE_DEVICE_CD_ROM;
        *characteristics = DISC_VOLUME_FILE_REMOVABLE_MEDIA |
                           DISC_VOLUME_FILE_READ_ONLY_DEVICE;
    }
}

static unsigned lower(unsigned ch)
{
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}

static bool separator(char ch)
{
    return ch == '\\' || ch == '/';
}

/* Case-insensitive prefix that ends at the name's end or a separator. */
static unsigned device_prefix(const char *name, unsigned length, const char *device)
{
    unsigned i = 0;
    for (; device[i]; i++) {
        if (i == length || lower((uint8_t)name[i]) != lower((uint8_t)device[i])) {
            return 0;
        }
    }
    if (i < length && !separator(name[i])) {
        return 0;
    }
    return i;
}

unsigned disc_volume_drive_prefix(const char *name, unsigned length)
{
    unsigned count = device_prefix(name, length, "\\??\\d:");
    if (!count) {
        count = device_prefix(name, length, "\\dosdevices\\d:");
    }
    return count ? count : device_prefix(name, length, "d:");
}

unsigned disc_volume_prefix(const char *name, unsigned length, bool drive_link)
{
    unsigned count = device_prefix(name, length, optical);
    if (!count && virtual_mode) {
        count = device_prefix(name, length, virtual_device);
    }
    if (!count && drive_link) {
        count = disc_volume_drive_prefix(name, length);
    }
    return count;
}

bool disc_volume_is_link_target(const char *name, unsigned length)
{
    unsigned count = device_prefix(name, length, optical);
    if (!count && virtual_mode) {
        count = device_prefix(name, length, virtual_device);
    }
    /* "\Device\CdRom0" or "\Device\CdRom0\": the volume root. */
    while (count && count < length && separator(name[count])) {
        count++;
    }
    return count && count == length;
}

/* Callers validate the root and serialize updates with the handle lock. */
bool disc_link_create(enum disc_link *link, const char *target, unsigned length)
{
    if (*link == DISC_TITLE_LINK || *link == DISC_ALIAS_LINK) {
        return false;
    }
    *link = device_prefix(target, length, virtual_device) ?
            DISC_ALIAS_LINK : DISC_TITLE_LINK;
    return true;
}

bool disc_link_delete(enum disc_link *link)
{
    bool present = *link != DISC_UNLINKED;
    *link = DISC_UNLINKED;
    return present;
}

const char *disc_link_target(enum disc_link link, uint16_t *length)
{
    if (link == DISC_ALIAS_LINK) {
        *length = sizeof(virtual_device) - 1;
        return virtual_device;
    }
    *length = link == DISC_UNLINKED ? 0 : sizeof(optical) - 1;
    return *length ? optical : 0;
}

static unsigned launch_prefix(const char *path)
{
    static const char *const devices[] = { optical, virtual_device, "\\??\\D:" };
    for (unsigned d = 0; d < sizeof(devices) / sizeof(devices[0]); d++) {
        unsigned i = 0;
        for (; devices[d][i]; i++) {
            if (lower((uint8_t)path[i]) != lower((uint8_t)devices[d][i])) {
                break;
            }
        }
        if (!devices[d][i] && (path[i] == '\\' || path[i] == ';')) {
            return i;
        }
    }
    return 0;
}

bool disc_volume_launch_path(const char *path, char *out, unsigned room)
{
    unsigned i = launch_prefix(path);
    if (!i || !room) {
        return false;
    }
    unsigned n = 0;
    bool file_part = false;
    while (path[i] == '\\') {
        i++;
    }
    for (; path[i] && i < 520; i++) {
        char ch = path[i];
        if (ch == ';') {
            if (file_part) {
                return false;
            }
            file_part = true;
            if (n) {
                ch = '\\';
            } else {
                continue;
            }
        }
        if (n + 1 >= room) {
            return false;
        }
        out[n++] = ch;
    }
    out[n] = 0;
    return file_part && n > 0 && out[n - 1] != '\\';
}

bool disc_volume_is_dashboard(const char *path)
{
    const char *name = "xboxdash.xbe";
    unsigned length = 0, start = 0;
    while (path[length] && length < 520) {
        if (path[length] == '\\' || path[length] == '/' || path[length] == ';' ||
            path[length] == ':') {
            start = length + 1;
        }
        length++;
    }
    if (length - start == sizeof("dashupdate.xbe") - 1) {
        name = "dashupdate.xbe";
    } else if (length - start != sizeof("xboxdash.xbe") - 1) {
        return false;
    }
    for (unsigned i = 0; i < length - start; i++) {
        if (lower((uint8_t)path[start + i]) != (unsigned)name[i]) {
            return false;
        }
    }
    return true;
}
