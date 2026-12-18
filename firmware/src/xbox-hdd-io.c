/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Hard disk files for titles: \Device\Harddisk0\PartitionN paths, the
 * drive letters titles link to them (E:, T:, U: and so on), and the NT file
 * calls on those handles, backed by the FATX code in fatx.c.
 *
 * Sources: the Xbox NT file ABI (structures and status codes) from
 * XboxDev/nxdk's xboxkrnl.h; NtCreateFile dispositions, options and
 * FILE_INFORMATION classes from Microsoft's public WDK documentation; the
 * stock partition table from xboxdevwiki.net/Hard_Drive. Original code.
 *
 * Partitions 1 (E:) and 3-5 (X:, Y:, Z: caches) are writable. Partition 2
 * (C:, the system partition) is read-only. A partition that doesn't hold a
 * FATX volume reports STATUS_UNRECOGNIZED_VOLUME.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ata.h"
#include "console.h"
#include "fatx.h"
#include "kapi.h"
#include "kheap.h"
#include "mm.h"
#include "timer.h"
#include "sched.h"
#include "xbox-hdd-io.h"
#include "xbox-directory.h"
#include "xbox-hdd-layout.h"

#define STATUS_SUCCESS               0x00000000u
#define STATUS_NO_MORE_FILES         0x80000006u
#define STATUS_INVALID_INFO_CLASS    0xc0000003u
#define STATUS_INFO_LENGTH_MISMATCH  0xc0000004u
#define STATUS_INVALID_HANDLE        0xc0000008u
#define STATUS_INVALID_PARAMETER     0xc000000du
#define STATUS_END_OF_FILE           0xc0000011u
#define STATUS_ACCESS_DENIED         0xc0000022u
#define STATUS_BUFFER_TOO_SMALL      0xc0000023u
#define STATUS_OBJECT_NAME_INVALID   0xc0000033u
#define STATUS_OBJECT_NAME_NOT_FOUND 0xc0000034u
#define STATUS_OBJECT_NAME_COLLISION 0xc0000035u
#define STATUS_OBJECT_PATH_NOT_FOUND 0xc000003au
#define STATUS_SHARING_VIOLATION     0xc0000043u
#define STATUS_NOT_SAME_DEVICE       0xc00000d4u
#define STATUS_DISK_FULL             0xc000007fu
#define STATUS_MEDIA_WRITE_PROTECTED 0xc00000a2u
#define STATUS_FILE_IS_A_DIRECTORY   0xc00000bau
#define STATUS_NOT_SUPPORTED         0xc00000bbu
#define STATUS_DIRECTORY_NOT_EMPTY   0xc0000101u
#define STATUS_FILE_CORRUPT_ERROR    0xc0000102u
#define STATUS_NOT_A_DIRECTORY       0xc0000103u
#define STATUS_INSUFFICIENT_RESOURCES 0xc000009au
#define STATUS_TOO_MANY_OPENED_FILES 0xc000011fu
#define STATUS_UNRECOGNIZED_VOLUME   0xc000014fu
#define STATUS_IO_DEVICE_ERROR       0xc0000185u

/* NtCreateFile (WDK). */
#define FILE_SUPERSEDE    0
#define FILE_OPEN         1
#define FILE_CREATE       2
#define FILE_OPEN_IF      3
#define FILE_OVERWRITE    4
#define FILE_OVERWRITE_IF 5
#define FILE_DIRECTORY_FILE     0x00000001u
#define FILE_NON_DIRECTORY_FILE 0x00000040u
#define FILE_DELETE_ON_CLOSE    0x00001000u
#define INFO_SUPERSEDED  0
#define INFO_OPENED      1
#define INFO_CREATED     2
#define INFO_OVERWRITTEN 3
/* Access bits that need a writable file: write data, append, write
 * attributes, write EA, DELETE, WRITE_DAC, WRITE_OWNER, GENERIC_WRITE,
 * GENERIC_ALL. */
#define WRITE_ACCESS 0x500d0116u
#define CAN_READ     0x80000001u   /* GENERIC_READ, FILE_READ_DATA */
#define CAN_WRITE    0x40000006u   /* GENERIC_WRITE, write/append data */

#define HDD_HANDLE_BASE 0x48000000u
#define HDD_HANDLE_SLOT_BITS 9
#define HDD_HANDLE_SLOT_MASK ((1u << HDD_HANDLE_SLOT_BITS) - 1u)
#define HDD_HANDLE_SERIAL_MASK (0x00ffffffu >> HDD_HANDLE_SLOT_BITS)
#define HDD_INITIAL_FILES 256
#define HDD_MAX_FILES (1 << HDD_HANDLE_SLOT_BITS)
#define MAX_LINKS 16

struct object_attributes {
    uint32_t root;
    const struct ansi_string *name;
    uint32_t flags;
};

struct io_status {
    uint32_t result, bytes;
};

struct directory_information {
    uint32_t next, index;
    uint64_t timestamps[4], size, allocation;
    uint32_t attributes, name_length;
    char name[];
};

_Static_assert(offsetof(struct directory_information, name) == 64,
               "Xbox FILE_DIRECTORY_INFORMATION ABI");

/* ---- partitions ----------------------------------------------------------- */

struct partition {
    uint32_t number;
    bool tried, mounted;
    struct fatx_volume volume;
};
static struct partition partitions[XBOX_HDD_PARTITION_COUNT];
static struct kapi_mutex lock;

static int read_parts(void *context, uint32_t lba, uint32_t count, void *buffer)
{
    const struct partition *p = context;
    uint32_t start = xbox_hdd_partitions[p->number].start;
    return ata_read_sectors(start + lba, count, buffer) == ATA_OK ? 0 : -1;
}

static int read_part(void *context, uint32_t lba, void *buffer)
{
    return read_parts(context, lba, 1, buffer);
}

static int write_part(void *context, uint32_t lba, uint32_t count,
                      const void *buffer)
{
    const struct partition *p = context;
    uint32_t start = xbox_hdd_partitions[p->number].start;
    return ata_write_sectors(start + lba, count, buffer) == ATA_OK ? 0 : -1;
}

static int zero_part(void *context, uint32_t lba, uint32_t count)
{
    const struct partition *p = context;
    uint32_t start = xbox_hdd_partitions[p->number].start;
    enum ata_result result = ata_write_zeros(start + lba, count);
    return result == ATA_OK ? 0 : result == ATA_UNSUPPORTED ? 1 : -1;
}

/* Mount on first use. Returns NULL with *status set on failure. */
static struct partition *partition(uint32_t number, uint32_t *status)
{
    if (number == 0 || number >= XBOX_HDD_PARTITION_COUNT) {
        *status = STATUS_OBJECT_NAME_NOT_FOUND;
        return NULL;
    }
    struct partition *p = &partitions[number];
    if (!p->tried) {
        const struct xbox_hdd_partition *layout = &xbox_hdd_partitions[number];
        p->tried = true;
        p->number = number;
        uint32_t disk = ata_sector_count();
        int result = FATX_INVALID;
        if (layout->start < disk) {
            uint32_t sectors = layout->sectors;
            if (sectors > disk - layout->start) {
                sectors = disk - layout->start;
            }
            result = layout->writable ?
                fatx_mount_rw(&p->volume, sectors, read_part, write_part, p) :
                fatx_mount(&p->volume, sectors, read_part, p);
        }
        p->mounted = result == FATX_OK;
        p->volume.read_sectors = read_parts;
        if (p->mounted && layout->writable) {
            p->volume.write_zeros = zero_part;
        }
        kprintf("  [kernel] hard disk partition %u: %s\n", number,
                p->mounted ? (layout->writable ?
                              "FATX, writable" : "FATX, read-only") :
                disk ? "no FATX volume" : "no disk");
    }
    if (!p->mounted) {
        *status = ata_sector_count() ? STATUS_UNRECOGNIZED_VOLUME :
                                       STATUS_OBJECT_PATH_NOT_FOUND;
        return NULL;
    }
    return p;
}

static uint32_t fatx_status(int result)
{
    switch (result) {
    case FATX_OK:            return STATUS_SUCCESS;
    case FATX_NOT_FOUND:     return STATUS_OBJECT_NAME_NOT_FOUND;
    case FATX_PATH_NOT_FOUND: return STATUS_OBJECT_PATH_NOT_FOUND;
    case FATX_EXISTS:        return STATUS_OBJECT_NAME_COLLISION;
    case FATX_FULL:          return STATUS_DISK_FULL;
    case FATX_READ_ONLY:     return STATUS_MEDIA_WRITE_PROTECTED;
    case FATX_NOT_EMPTY:     return STATUS_DIRECTORY_NOT_EMPTY;
    case FATX_IS_DIRECTORY:  return STATUS_FILE_IS_A_DIRECTORY;
    case FATX_NOT_DIRECTORY: return STATUS_NOT_A_DIRECTORY;
    case FATX_INVALID:       return STATUS_OBJECT_NAME_INVALID;
    case FATX_CORRUPT:       return STATUS_FILE_CORRUPT_ERROR;
    default:                 return STATUS_IO_DEVICE_ERROR;
    }
}

/* FAT timestamp (date << 16 | time) from the RTC; years count from 2000. */
static uint32_t now(void)
{
    struct rtc_time t;
    rtc_read(&t);
    uint32_t year = t.year >= 2000 && t.year < 2128 ? t.year - 2000 : 0;
    uint32_t date = year << 9 | (uint32_t)t.month << 5 | t.day;
    uint32_t time = (uint32_t)t.hour << 11 | (uint32_t)t.minute << 5 |
                    t.second / 2;
    return date << 16 | time;
}

/* FAT timestamp to 100 ns units since 1601 (0 if unset). */
static uint64_t nt_time(uint32_t fat)
{
    uint32_t date = fat >> 16, time = fat & 0xFFFF;
    uint32_t y = 2000 + (date >> 9), m = (date >> 5) & 15, d = date & 31;
    if (!fat || m < 1 || m > 12 || d < 1) {
        return 0;
    }
    /* days from 1601-01-01 (public-domain days-from-civil algorithm) */
    uint32_t yy = y - (m <= 2);
    uint32_t era = yy / 400, yoe = yy - era * 400;
    uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    uint32_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 584694;
    uint64_t seconds = (uint64_t)days * 86400 + (time >> 11) * 3600 +
                       ((time >> 5) & 63) * 60 + (time & 31) * 2;
    return seconds * 10000000u;
}

/* ---- names and drive letters ------------------------------------------- */

static unsigned fold(unsigned ch)
{
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}

static bool is_sep(char ch)
{
    return ch == '\\' || ch == '/';
}

/* Case-insensitive prefix of a counted string. */
static bool starts(const char *s, uint32_t n, const char *prefix, uint32_t *used)
{
    uint32_t i = 0;
    for (; prefix[i]; i++) {
        if (i == n || fold((uint8_t)s[i]) != (unsigned)prefix[i]) {
            return false;
        }
    }
    *used = i;
    return true;
}

/* \Device\Harddisk0\PartitionN[\...]: partition number and rest of path. */
static bool device_path(const char *s, uint32_t n, uint32_t *number,
                        uint32_t *rest)
{
    uint32_t used;
    if (!starts(s, n, "\\device\\harddisk0\\partition", &used) || used == n) {
        return false;
    }
    uint32_t digit = (uint8_t)s[used] - '0';
    if (digit > 9 || (used + 1 < n && !is_sep(s[used + 1]))) {
        return false;
    }
    *number = digit;
    *rest = used + 1;
    return true;
}

/* A drive letter link: letter -> partition + directory inside it. */
static struct {
    char letter;
    uint8_t partition;
    uint16_t length;
    char path[128];
} links[MAX_LINKS];

/* \??\X:, \DosDevices\X: or X: : the letter and the rest of the path. */
static bool drive_path(const char *s, uint32_t n, char *letter, uint32_t *rest)
{
    uint32_t used = 0;
    if (!starts(s, n, "\\??\\", &used) && !starts(s, n, "\\dosdevices\\", &used)) {
        used = 0;
    }
    if (used + 2 > n || s[used + 1] != ':') {
        return false;
    }
    char ch = (char)fold((uint8_t)s[used]);
    if (ch < 'a' || ch > 'z' || (used + 2 < n && !is_sep(s[used + 2]))) {
        return false;
    }
    *letter = ch;
    *rest = used + 2;
    return true;
}

static int find_link(char letter)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (links[i].letter == letter) {
            return i;
        }
    }
    return -1;
}

/* Join the partition-relative directory of a link with the rest of a
 * name into out (no device part). Returns false if too long. */
static bool join(char *out, uint32_t room, uint32_t *length,
                 const char *a, uint32_t an, const char *b, uint32_t bn)
{
    if (an + bn + 1 > room) {
        return false;
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < an; i++) {
        out[n++] = a[i];
    }
    if (bn && an && !is_sep(b[0])) {
        out[n++] = '\\';
    }
    for (uint32_t i = 0; i < bn; i++) {
        out[n++] = b[i];
    }
    *length = n;
    return true;
}

/* Resolve a full name to a partition and a partition-relative path. */
static bool resolve(const struct ansi_string *name, uint32_t *number,
                    char *path, uint32_t room, uint32_t *length)
{
    uint32_t rest;
    if (device_path(name->buffer, name->length, number, &rest)) {
        return join(path, room, length, "", 0, name->buffer + rest,
                    name->length - rest);
    }
    char letter;
    if (drive_path(name->buffer, name->length, &letter, &rest)) {
        int i = find_link(letter);
        if (i < 0) {
            return false;
        }
        *number = links[i].partition;
        return join(path, room, length, links[i].path, links[i].length,
                    name->buffer + rest, name->length - rest);
    }
    return false;
}

/* ---- handles --------------------------------------------------------------- */

#define RAW_WRITE_LIMIT (0x00080000u / 512)
static uint32_t raw_io_at(uint32_t base, uint32_t sectors, uint32_t write_limit,
                          uint64_t offset, uint8_t *buffer, uint32_t size,
                          bool write);

struct hdd_file {
    uint32_t handle, access, share, options;
    struct partition *part;
    struct fatx_entry entry;
    uint64_t position;
    uint32_t next_index;         /* directory listing position */
    struct ansi_string *pattern;
    bool delete_on_close;
    /* Bytes from valid to entry.size were added by a resize and not
     * written yet: they read as zeros and are filled in on disk only when
     * a write skips past them or the last handle closes. The same for
     * every handle of one file. */
    uint32_t valid;
    bool raw;                    /* raw sectors: Partition0 or a volume */
    uint32_t raw_start, raw_sectors;
    bool raw_writable, raw_dirty;
    char path[256];              /* partition-relative, for relative opens */
    uint32_t path_length;
};
static struct hdd_file *files;
static int file_capacity;

static bool same_entry(const struct hdd_file *f, const struct partition *part,
                       const struct fatx_entry *entry)
{
    return f->handle && !f->raw && f->part == part &&
           f->entry.dirent_lba == entry->dirent_lba &&
           f->entry.dirent_offset == entry->dirent_offset;
}

static void update_open_entries(const struct partition *part,
                                const struct fatx_entry *entry)
{
    for (int i = 0; i < file_capacity; i++) {
        if (same_entry(&files[i], part, entry)) {
            files[i].entry = *entry;
            if (files[i].valid > entry->size) {
                files[i].valid = entry->size;
            }
        }
    }
}

static void set_valid(const struct partition *part,
                      const struct fatx_entry *entry, uint32_t valid)
{
    for (int i = 0; i < file_capacity; i++) {
        if (same_entry(&files[i], part, entry)) {
            files[i].valid = valid < files[i].entry.size ? valid :
                                                           files[i].entry.size;
        }
    }
}

/* Write the zeros a lazy resize left out, up to end. */
static int fill_to(struct hdd_file *f, uint32_t end)
{
    if (end > f->entry.size) {
        end = f->entry.size;
    }
    if (f->valid >= end) {
        return FATX_OK;
    }
    /* A title can close a newly extended cache file hundreds of MiB long.
     * Supply a DMA-capable buffer for contiguous sectors. Under memory
     * pressure FATX still zeroes the same range in smaller writes. */
    const unsigned pages = 32;
    uint32_t length = end - f->valid;
    void *scratch = length >= pages * MM_PAGE_SIZE ? mm_alloc_pages(pages) : NULL;
    int result = fatx_zero_range(&f->part->volume, &f->entry, f->valid, length,
                                 scratch, pages * MM_PAGE_SIZE);
    if (scratch) {
        mm_free_pages(scratch, pages);
    }
    if (result == FATX_OK) {
        set_valid(f->part, &f->entry, end);
    }
    return result;
}

static uint32_t share_access(uint32_t access)
{
    uint32_t share = 0;
    if (access & (CAN_READ | 0x10000000u)) {
        share |= 1;
    }
    if (access & (CAN_WRITE | 0x10000000u)) {
        share |= 2;
    }
    if (access & 0x10010000u) {
        share |= 4;
    }
    return share;
}
static uint16_t serial;

static struct hdd_file *get(uint32_t handle)
{
    if (!files || (handle & 0xFF000000u) != HDD_HANDLE_BASE) {
        return NULL;
    }
    unsigned slot = handle & HDD_HANDLE_SLOT_MASK;
    if (slot >= (unsigned)file_capacity) {
        return NULL;
    }
    struct hdd_file *f = &files[slot];
    return f->handle == handle ? f : NULL;
}

/* The caller holds the HDD lock. Grow only when a title needs more slots. */
static int reserve_slot(uint32_t *status)
{
    for (int i = 0; i < file_capacity; i++) {
        if (!files[i].handle) {
            return i;
        }
    }
    if (file_capacity == HDD_MAX_FILES) {
        *status = STATUS_TOO_MANY_OPENED_FILES;
        return -1;
    }
    int capacity = file_capacity ? HDD_MAX_FILES : HDD_INITIAL_FILES;
    struct hdd_file *expanded = kzalloc(capacity * sizeof(*expanded));
    if (!expanded) {
        *status = STATUS_INSUFFICIENT_RESOURCES;
        return -1;
    }
    for (int i = 0; i < file_capacity; i++) {
        expanded[i] = files[i];
    }
    int first_free = file_capacity;
    kfree(files);
    files = expanded;
    file_capacity = capacity;
    return first_free;
}

static uint32_t new_handle(int slot)
{
    uint32_t generation = ++serial & HDD_HANDLE_SERIAL_MASK;
    return HDD_HANDLE_BASE | (generation << HDD_HANDLE_SLOT_BITS) | (uint32_t)slot;
}

static uint32_t raw_io(struct hdd_file *f, uint64_t offset, uint8_t *buffer,
                       uint32_t size, bool write)
{
    uint32_t limit = f->raw_start == 0 ? RAW_WRITE_LIMIT :
                     f->raw_writable ? f->raw_sectors : 0;
    uint32_t status = raw_io_at(f->raw_start, f->raw_sectors, limit, offset,
                                buffer, size, write);
    if (write && f->raw_start) {
        for (int i = 0; i < file_capacity; i++) {
            if (files[i].handle && files[i].part == f->part) {
                files[i].entry.cursor = (struct fatx_chain){0};
            }
        }
        f->raw_dirty = true;
    }
    return status;
}

/* Forget a partition's mounted state, so the next use reads it again
 * (after raw writes, such as a title formatting its cache). */
static void unmount(uint32_t number)
{
    if (number && number < XBOX_HDD_PARTITION_COUNT) {
        partitions[number].tried = false;
        partitions[number].mounted = false;
    }
}

static uint32_t finish(struct io_status *io, uint32_t status, uint32_t bytes)
{
    if (io) {
        io->result = status;
        io->bytes = bytes;
    }
    return status;
}

static void take_lock(void)
{
    kapi_mutex_lock(&lock, KAPI_WAIT_FOREVER);
}

static void drop_lock(void)
{
    kapi_mutex_unlock(&lock);
}

bool xbox_hdd_is_handle(uint32_t handle)
{
    return get(handle) != NULL;
}

bool xbox_hdd_claims_name(uint32_t root, const void *string)
{
    const struct ansi_string *name = string;
    if (root) {
        return get(root) != NULL;
    }
    if (!name || !name->buffer || name->length > name->capacity) {
        return false;
    }
    uint32_t number, rest;
    char letter;
    if (device_path(name->buffer, name->length, &number, &rest)) {
        return true;
    }
    return drive_path(name->buffer, name->length, &letter, &rest) &&
           find_link(letter) >= 0;
}

/* ---- Partition0: the raw disk ----------------------------------------------
 * Reads may touch any byte. Writes are limited to the configuration area in
 * front of the first partition (X: starts at byte 0x80000), which holds the
 * refurb sector and similar records; the partitions themselves are only
 * written through FATX. */


static uint32_t raw_io_at(uint32_t base, uint32_t sectors, uint32_t write_limit,
                          uint64_t offset, uint8_t *buffer, uint32_t size,
                          bool write)
{
    uint64_t length = (uint64_t)sectors * 512;
    if (offset >= length) {
        return STATUS_END_OF_FILE;
    }
    if (size > length - offset) {
        return STATUS_INVALID_PARAMETER;
    }
    uint8_t sector[512];
    while (size) {
        uint32_t rel = (uint32_t)(offset >> 9);
        uint32_t lba = base + rel;
        uint32_t start = (uint32_t)offset & 511;
        uint32_t bytes = 512 - start < size ? 512 - start : size;
        if (write && rel >= write_limit) {
            kprintf("  [kernel] raw disk write refused at sector %u\n", lba);
            return STATUS_ACCESS_DENIED;
        }
        if (!write || bytes != 512) {
            if (ata_read_sectors(lba, 1, sector) != ATA_OK) {
                return STATUS_IO_DEVICE_ERROR;
            }
        }
        for (uint32_t i = 0; i < bytes; i++) {
            if (write) {
                sector[start + i] = buffer[i];
            } else {
                buffer[i] = sector[start + i];
            }
        }
        if (write && ata_write_sectors(lba, 1, sector) != ATA_OK) {
            return STATUS_IO_DEVICE_ERROR;
        }
        buffer += bytes;
        size -= bytes;
        offset += bytes;
    }
    return STATUS_SUCCESS;
}

/* ---- NtCreateFile / NtOpenFile -------------------------------------------- */

/* Split path into parent and last component. */
static void split(const char *path, uint32_t length, uint32_t *parent,
                  uint32_t *name_start)
{
    while (length && is_sep(path[length - 1])) {
        length--;
    }
    uint32_t i = length;
    while (i && !is_sep(path[i - 1])) {
        i--;
    }
    *name_start = i;
    *parent = i;
}

uint32_t xbox_hdd_create(uint32_t *handle, uint32_t access, const void *attrs,
                         void *iosb, uint32_t share, uint32_t disposition,
                         uint32_t options)
{
    const struct object_attributes *object = attrs;
    struct io_status *io = iosb;
    if (!handle || !io || !object || !object->name || !object->name->buffer ||
        disposition > FILE_OVERWRITE_IF ||
        (options & (FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE)) ==
            (FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE)) {
        return finish(io, STATUS_INVALID_PARAMETER, 0);
    }
    take_lock();
    uint32_t status;
    char path[256];
    uint32_t length = 0, number = 0;
    struct partition *part = NULL;

    if (object->root) {
        struct hdd_file *root = get(object->root);
        const struct ansi_string *name = object->name;
        if (!root) {
            status = STATUS_INVALID_HANDLE;
            goto out;
        }
        if (root->raw || !(root->entry.attributes & FATX_ATTR_DIRECTORY)) {
            status = STATUS_NOT_A_DIRECTORY;
            goto out;
        }
        if (!join(path, sizeof path, &length, root->path, root->path_length,
                  name->buffer, name->length)) {
            status = STATUS_OBJECT_NAME_INVALID;
            goto out;
        }
        part = root->part;
    } else {
        if (!resolve(object->name, &number, path, sizeof path, &length)) {
            status = STATUS_OBJECT_PATH_NOT_FOUND;
            goto out;
        }
        if (number == 0) {
            /* The raw disk: only the device itself, opened, not created. */
            bool name_only = true;
            for (uint32_t i = 0; i < length; i++) {
                name_only &= is_sep(path[i]);
            }
            if (!ata_sector_count()) {
                status = STATUS_OBJECT_PATH_NOT_FOUND;
            } else if (!name_only) {
                status = STATUS_OBJECT_NAME_NOT_FOUND;
            } else if (disposition != FILE_OPEN && disposition != FILE_OPEN_IF) {
                status = STATUS_ACCESS_DENIED;
            } else {
                int slot = reserve_slot(&status);
                if (slot < 0) {
                    goto out;
                }
                struct hdd_file *f = &files[slot];
                *f = (struct hdd_file){
                    .access = access, .share = share, .options = options,
                    .part = &partitions[0], .raw = true, .raw_start = 0,
                    .raw_sectors = ata_sector_count(),
                };
                f->handle = new_handle(slot);
                *handle = f->handle;
                drop_lock();
                return finish(io, STATUS_SUCCESS, INFO_OPENED);
            }
            goto out;
        }
        if (length == 0 && number < XBOX_HDD_PARTITION_COUNT) {
            /* The device name alone, without a trailing separator, is the
             * volume itself: raw sectors of the partition, which need not
             * hold a FATX volume yet (a title may be about to format it). */
            uint32_t disk = ata_sector_count();
            if (!disk || xbox_hdd_partitions[number].start >= disk) {
                status = STATUS_OBJECT_PATH_NOT_FOUND;
                goto out;
            }
            int slot = reserve_slot(&status);
            if (slot < 0) {
                goto out;
            }
            uint32_t sectors = xbox_hdd_partitions[number].sectors;
            if (sectors > disk - xbox_hdd_partitions[number].start) {
                sectors = disk - xbox_hdd_partitions[number].start;
            }
            partitions[number].number = number;
            struct hdd_file *f = &files[slot];
            *f = (struct hdd_file){
                .access = access, .share = share, .options = options,
                .part = &partitions[number], .raw = true,
                .raw_start = xbox_hdd_partitions[number].start,
                .raw_sectors = sectors,
                .raw_writable = xbox_hdd_partitions[number].writable,
            };
            f->handle = new_handle(slot);
            *handle = f->handle;
            drop_lock();
            return finish(io, STATUS_SUCCESS, INFO_OPENED);
        }
        part = partition(number, &status);
        if (!part) {
            goto out;
        }
    }

    int slot = reserve_slot(&status);
    if (slot < 0) {
        goto out;
    }
    bool want_write = (access & WRITE_ACCESS) || disposition != FILE_OPEN ||
                      (options & FILE_DELETE_ON_CLOSE);
    struct fatx_volume *volume = &part->volume;
    struct fatx_entry entry;
    uint32_t info = INFO_OPENED;
    int result = fatx_lookup(volume, path, length, &entry);
    if (result == FATX_OK) {
        uint32_t requested = share_access(access);
        if (options & FILE_DELETE_ON_CLOSE) {
            requested |= 4;
        }
        for (int i = 0; i < file_capacity; i++) {
            struct hdd_file *open = &files[i];
            if (same_entry(open, part, &entry) &&
                ((requested & ~open->share) || (share_access(open->access) & ~share) ||
                 open->delete_on_close)) {
                status = 0xc0000043u;     /* STATUS_SHARING_VIOLATION */
                goto out;
            }
        }
    }

    if (result == FATX_NOT_FOUND) {
        if (disposition == FILE_OPEN || disposition == FILE_OVERWRITE) {
            status = STATUS_OBJECT_NAME_NOT_FOUND;
            goto out;
        }
        uint32_t parent_length, name_start;
        split(path, length, &parent_length, &name_start);
        uint32_t name_end = length;
        while (name_end > name_start && is_sep(path[name_end - 1])) {
            name_end--;
        }
        struct fatx_entry parent;
        result = fatx_lookup(volume, path, parent_length, &parent);
        if (result == FATX_NOT_FOUND) {
            status = STATUS_OBJECT_PATH_NOT_FOUND;
            goto out;
        }
        if (result == FATX_OK) {
            result = fatx_create(volume, &parent, path + name_start,
                                 name_end - name_start,
                                 (options & FILE_DIRECTORY_FILE) != 0, now(),
                                 &entry);
        }
        if (result != FATX_OK) {
            status = fatx_status(result);
            goto out;
        }
        info = INFO_CREATED;
    } else if (result != FATX_OK) {
        status = fatx_status(result);
        goto out;
    } else {
        bool directory = entry.attributes & FATX_ATTR_DIRECTORY;
        if (disposition == FILE_CREATE) {
            status = STATUS_OBJECT_NAME_COLLISION;
            goto out;
        }
        if ((options & FILE_DIRECTORY_FILE) && !directory) {
            status = STATUS_NOT_A_DIRECTORY;
            goto out;
        }
        if ((options & FILE_NON_DIRECTORY_FILE) && directory) {
            status = STATUS_FILE_IS_A_DIRECTORY;
            goto out;
        }
        if (disposition == FILE_SUPERSEDE || disposition == FILE_OVERWRITE ||
            disposition == FILE_OVERWRITE_IF) {
            if (directory) {
                status = STATUS_FILE_IS_A_DIRECTORY;
                goto out;
            }
            if ((entry.attributes & FATX_ATTR_READ_ONLY) ||
                !volume->write_sectors) {
                status = (entry.attributes & FATX_ATTR_READ_ONLY) ?
                         STATUS_ACCESS_DENIED : STATUS_MEDIA_WRITE_PROTECTED;
                goto out;
            }
            result = fatx_set_size(volume, &entry, 0, now());
            if (result != FATX_OK) {
                status = fatx_status(result);
                goto out;
            }
            update_open_entries(part, &entry);
            info = disposition == FILE_SUPERSEDE ? INFO_SUPERSEDED :
                                                   INFO_OVERWRITTEN;
        } else if (want_write && (access & WRITE_ACCESS) &&
                   !volume->write_sectors) {
            status = STATUS_MEDIA_WRITE_PROTECTED;
            goto out;
        }
    }

    struct hdd_file *f = &files[slot];
    *f = (struct hdd_file){
        .access = access, .share = share, .options = options, .part = part,
        .entry = entry, .delete_on_close = (options & FILE_DELETE_ON_CLOSE) != 0,
        .path_length = length, .valid = entry.size,
    };
    /* Another handle may have a lazy resize pending on this file. */
    for (int i = 0; i < file_capacity; i++) {
        if (i != slot && same_entry(&files[i], part, &entry) &&
            files[i].valid < f->valid) {
            f->valid = files[i].valid;
        }
    }
    for (uint32_t i = 0; i < length; i++) {
        f->path[i] = path[i];
    }
    f->handle = new_handle(slot);
    *handle = f->handle;
    drop_lock();
    return finish(io, STATUS_SUCCESS, info);

out:
    drop_lock();
    return finish(io, status, 0);
}

/* ---- per-handle calls ------------------------------------------------------- */

uint32_t xbox_hdd_close(uint32_t handle)
{
    take_lock();
    struct hdd_file *f = get(handle);
    uint32_t status = STATUS_INVALID_HANDLE;
    if (f) {
        status = STATUS_SUCCESS;
        if (f->raw && f->raw_dirty) {
            unmount(f->part->number);
        }
        if (!f->raw && !f->delete_on_close && f->valid < f->entry.size) {
            bool still_open = false;
            for (int i = 0; i < file_capacity; i++) {
                still_open |= &files[i] != f && same_entry(&files[i], f->part,
                                                          &f->entry);
            }
            if (!still_open) {
                int result = fill_to(f, f->entry.size);
                if (result != FATX_OK) {
                    status = fatx_status(result);
                    kprintf("  [kernel] filling a resized file on close "
                            "failed: %d\n", result);
                }
            }
        }
        if (f->delete_on_close && !f->raw) {
            bool still_open = false;
            for (int i = 0; i < file_capacity; i++) {
                struct hdd_file *other = &files[i];
                if (other != f && same_entry(other, f->part, &f->entry)) {
                    other->delete_on_close = true;
                    still_open = true;
                }
            }
            int result = still_open ? FATX_OK :
                         fatx_delete(&f->part->volume, &f->entry);
            if (result != FATX_OK) {
                kprintf("  [kernel] delete on close failed: %d\n", result);
            }
        }
        kfree(f->pattern);
        f->pattern = NULL;
        f->handle = 0;
    }
    drop_lock();
    return status;
}

uint32_t xbox_hdd_read(uint32_t handle, void *iosb, void *out, uint32_t size,
                       const int64_t *offset)
{
    struct io_status *io = iosb;
    take_lock();
    struct hdd_file *f = get(handle);
    uint32_t status, bytes = 0;
    if (!f) {
        status = STATUS_INVALID_HANDLE;
    } else if (f->raw) {
        uint64_t pos = offset && *offset >= 0 ? (uint64_t)*offset : f->position;
        status = !size ? STATUS_SUCCESS : !out ? STATUS_INVALID_PARAMETER :
                 raw_io(f, pos, out, size, false);
        if (status == STATUS_SUCCESS) {
            bytes = size;
            f->position = pos + size;
        }
    } else if (f->entry.attributes & FATX_ATTR_DIRECTORY) {
        status = STATUS_FILE_IS_A_DIRECTORY;
    } else if (!(f->access & CAN_READ)) {
        status = STATUS_ACCESS_DENIED;
    } else if (size && !out) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        uint64_t pos = offset && *offset >= 0 ? (uint64_t)*offset : f->position;
        if (!size) {
            status = STATUS_SUCCESS;
        } else if (pos >= f->entry.size) {
            status = STATUS_END_OF_FILE;
        } else {
            bytes = f->entry.size - (uint32_t)pos;
            if (bytes > size) {
                bytes = size;
            }
            uint32_t stored = pos >= f->valid ? 0 :
                              f->valid - (uint32_t)pos < bytes ?
                              f->valid - (uint32_t)pos : bytes;
            int result = stored ? fatx_read_entry(&f->part->volume, &f->entry,
                                                  (uint32_t)pos, out, stored)
                                : FATX_OK;
            for (uint32_t i = stored; result == FATX_OK && i < bytes; i++) {
                ((uint8_t *)out)[i] = 0;    /* resized, not written yet */
            }
            status = fatx_status(result);
            if (result == FATX_OK) {
                f->position = pos + bytes;
            } else {
                bytes = 0;
            }
        }
    }
    drop_lock();
    if (bytes) {
        sched_disk_read_completed();
    }
    return finish(io, status, bytes);
}

uint32_t xbox_hdd_write(uint32_t handle, void *iosb, const void *in,
                        uint32_t size, const int64_t *offset)
{
    struct io_status *io = iosb;
    take_lock();
    struct hdd_file *f = get(handle);
    uint32_t status, bytes = 0;
    if (!f) {
        status = STATUS_INVALID_HANDLE;
    } else if (f->raw) {
        uint64_t pos = offset && *offset >= 0 ? (uint64_t)*offset : f->position;
        status = !size ? STATUS_SUCCESS : !in ? STATUS_INVALID_PARAMETER :
                 !(f->access & CAN_WRITE) ? STATUS_ACCESS_DENIED :
                 raw_io(f, pos, (uint8_t *)in, size, true);
        if (status == STATUS_SUCCESS) {
            bytes = size;
            f->position = pos + size;
        }
    } else if (f->entry.attributes & FATX_ATTR_DIRECTORY) {
        status = STATUS_FILE_IS_A_DIRECTORY;
    } else if (!(f->access & CAN_WRITE)) {
        status = STATUS_ACCESS_DENIED;
    } else if (size && !in) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        /* -1:-1 (FILE_WRITE_TO_END_OF_FILE) appends; -2 uses the position. */
        uint64_t pos = offset && *offset == -1 ? f->entry.size :
                       offset && *offset >= 0 ? (uint64_t)*offset : f->position;
        if (pos + size > UINT32_MAX) {
            status = STATUS_DISK_FULL;
        } else {
            /* Zeros for any not-yet-written bytes this write skips. */
            int result = pos > f->valid ? fill_to(f, (uint32_t)pos) : FATX_OK;
            uint32_t valid_after = f->valid;
            if (result == FATX_OK) {
                result = fatx_write(&f->part->volume, &f->entry, (uint32_t)pos,
                                    in, size, now());
                if (pos <= valid_after && pos + size > valid_after) {
                    valid_after = (uint32_t)(pos + size);
                }
            }
            status = fatx_status(result);
            if (result == FATX_OK) {
                update_open_entries(f->part, &f->entry);
                set_valid(f->part, &f->entry, valid_after);
                bytes = size;
                f->position = pos + size;
            }
        }
    }
    drop_lock();
    return finish(io, status, bytes);
}

uint32_t xbox_hdd_flush(uint32_t handle, void *iosb)
{
    if (!xbox_hdd_is_handle(handle)) {
        return finish(iosb, STATUS_INVALID_HANDLE, 0);
    }
    return finish(iosb, ata_flush() == ATA_OK ? STATUS_SUCCESS :
                        STATUS_IO_DEVICE_ERROR, 0);
}

static uint32_t copy_out(struct io_status *io, void *out, uint32_t room,
                         const void *value, uint32_t bytes)
{
    if (room < bytes) {
        return finish(io, STATUS_BUFFER_TOO_SMALL, 0);
    }
    if (!out) {
        return finish(io, STATUS_INVALID_PARAMETER, 0);
    }
    for (uint32_t i = 0; i < bytes; i++) {
        ((uint8_t *)out)[i] = ((const uint8_t *)value)[i];
    }
    return finish(io, STATUS_SUCCESS, bytes);
}

static uint64_t allocated(const struct hdd_file *f)
{
    uint64_t cb = (uint64_t)f->part->volume.sectors_per_cluster * 512;
    return ((uint64_t)f->entry.size + cb - 1) & ~(cb - 1);  /* cb: power of 2 */
}

static uint32_t nt_attributes(const struct fatx_entry *e)
{
    uint32_t a = e->attributes & 0x37;
    return a ? a : 0x80;    /* FILE_ATTRIBUTE_NORMAL */
}

uint32_t xbox_hdd_query_information(uint32_t handle, void *iosb, void *out,
                                    uint32_t room, uint32_t kind)
{
    struct io_status *io = iosb;
    take_lock();
    struct hdd_file *f = get(handle);
    uint32_t status;
    if (!f) {
        status = finish(io, STATUS_INVALID_HANDLE, 0);
    } else if (f->raw) {
        uint64_t disk = (uint64_t)f->raw_sectors * 512;
        switch (kind) {
        case 5: {
            struct { uint64_t allocated, eof; uint32_t links;
                     uint8_t delete_pending, directory, pad[2]; } standard =
                {disk, disk, 1, 0, 0, {0}};
            status = copy_out(io, out, room, &standard, sizeof standard);
            break;
        }
        case 14:
            status = copy_out(io, out, room, &f->position, sizeof f->position);
            break;
        case 17: {
            uint32_t alignment = 0;
            status = copy_out(io, out, room, &alignment, sizeof alignment);
            break;
        }
        default:
            kprintf("  [kernel] raw disk query class %u not supported\n", kind);
            status = finish(io, STATUS_INVALID_INFO_CLASS, 0);
            break;
        }
    } else {
        const struct fatx_entry *e = &f->entry;
        bool dir = e->attributes & FATX_ATTR_DIRECTORY;
        switch (kind) {
        case 4: { /* FileBasicInformation */
            struct { uint64_t times[4]; uint32_t attributes, pad; } basic = {
                {nt_time(e->times[0]), nt_time(e->times[2]),
                 nt_time(e->times[1]), nt_time(e->times[1])},
                nt_attributes(e), 0};
            status = copy_out(io, out, room, &basic, sizeof basic);
            break;
        }
        case 5: { /* FileStandardInformation */
            struct { uint64_t allocated, eof; uint32_t links;
                     uint8_t delete_pending, directory, pad[2]; } standard = {
                dir ? 0 : allocated(f), dir ? 0 : e->size, 1,
                f->delete_on_close, dir, {0}};
            status = copy_out(io, out, room, &standard, sizeof standard);
            break;
        }
        case 6: { /* FileInternalInformation: a stable id */
            uint64_t id = (uint64_t)f->part->number << 32 | e->cluster;
            status = copy_out(io, out, room, &id, sizeof id);
            break;
        }
        case 8:   /* FileAccessInformation */
            status = copy_out(io, out, room, &f->access, sizeof f->access);
            break;
        case 14:  /* FilePositionInformation */
            status = copy_out(io, out, room, &f->position, sizeof f->position);
            break;
        case 16: { /* FileModeInformation */
            uint32_t mode = f->options & 0x36;
            status = copy_out(io, out, room, &mode, sizeof mode);
            break;
        }
        case 17: { /* FileAlignmentInformation: byte aligned */
            uint32_t alignment = 0;
            status = copy_out(io, out, room, &alignment, sizeof alignment);
            break;
        }
        case 34: { /* FileNetworkOpenInformation */
            struct { uint64_t times[4], allocated, eof; uint32_t attributes,
                     pad; } net = {
                {nt_time(e->times[0]), nt_time(e->times[2]),
                 nt_time(e->times[1]), nt_time(e->times[1])},
                dir ? 0 : allocated(f), dir ? 0 : e->size, nt_attributes(e), 0};
            status = copy_out(io, out, room, &net, sizeof net);
            break;
        }
        default:
            kprintf("  [kernel] hard disk query class %u not supported\n", kind);
            status = finish(io, STATUS_INVALID_INFO_CLASS, 0);
            break;
        }
    }
    drop_lock();
    return status;
}

/* Xbox FILE_RENAME_INFORMATION contains a counted ANSI string. */
struct file_rename_information {
    uint8_t replace;
    uint32_t root;
    struct ansi_string name;
};

_Static_assert(sizeof(struct file_rename_information) == 16, "FILE_RENAME_INFORMATION ABI");

static uint32_t rename_file(struct hdd_file *f, const void *in, uint32_t bytes)
{
    if (bytes < sizeof(struct file_rename_information)) {
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    if (!mm_ram_range_present((uintptr_t)in, sizeof(struct file_rename_information))) {
        return STATUS_INVALID_PARAMETER;
    }
    const struct file_rename_information info = *(const struct file_rename_information *)in;
    if (!info.name.length || info.name.length > info.name.capacity ||
        !mm_ram_range_present((uintptr_t)info.name.buffer, info.name.length)) {
        return STATUS_OBJECT_NAME_INVALID;
    }

    char path[sizeof(f->path)];
    uint32_t number = f->part->number;
    uint32_t length;
    if (!info.root || info.root == 0xfffffffdu) {
        if (!resolve(&info.name, &number, path, sizeof(path), &length)) {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
    } else {
        const struct hdd_file *root = get(info.root);
        if (!root || root->raw) {
            return STATUS_INVALID_HANDLE;
        }
        if (!(root->entry.attributes & FATX_ATTR_DIRECTORY)) {
            return STATUS_NOT_A_DIRECTORY;
        }
        number = root->part->number;
        if (!join(path, sizeof(path), &length, root->path, root->path_length,
                  info.name.buffer, info.name.length)) {
            return STATUS_OBJECT_NAME_INVALID;
        }
    }
    if (number != f->part->number) {
        return STATUS_NOT_SAME_DEVICE;
    }

    struct fatx_volume *volume = &f->part->volume;
    struct fatx_entry parent, target;
    uint32_t parent_length, name_start;
    split(path, length, &parent_length, &name_start);
    int result = fatx_lookup(volume, path, parent_length, &parent);
    if (result != FATX_OK) {
        return fatx_status(result);
    }
    if (info.replace && fatx_lookup(volume, path, length, &target) == FATX_OK &&
        !same_entry(f, f->part, &target)) {
        for (int i = 0; i < file_capacity; i++) {
            if (same_entry(&files[i], f->part, &target)) {
                return STATUS_SHARING_VIOLATION;
            }
        }
    }
    struct fatx_entry moved = f->entry;
    const struct fatx_entry source = f->entry;
    result = fatx_move_file(volume, &moved, &parent, path + name_start,
                            length - name_start, info.replace);
    if (result == FATX_OK) {
        for (int i = 0; i < file_capacity; i++) {
            if (same_entry(&files[i], f->part, &source)) {
                files[i].entry = moved;
                files[i].path_length = length;
                for (uint32_t j = 0; j < length; j++) {
                    files[i].path[j] = path[j];
                }
            }
        }
    }
    return fatx_status(result);
}

/* A first free-space query scans the FAT. Keep the bulk I/O scratch off
 * the calling thread's stack and return it before reporting to the title. */
static int free_clusters(struct fatx_volume *volume, uint32_t *count)
{
    const uint32_t pages = 8;
    if (!volume->free_known && volume->read_sectors) {
        uint8_t *buffer = mm_alloc_pages(pages);
        if (buffer) {
            int status = fatx_free_clusters_buffered(volume, count, buffer,
                                     pages * MM_PAGE_SIZE / FATX_SECTOR_SIZE);
            mm_free_pages(buffer, pages);
            return status;
        }
    }
    return fatx_free_clusters(volume, count);
}

/* Titles fill their X:/Y:/Z: cache by sizing a temporary file to each disc
 * file's length and skipping the file when that fails, until nothing more
 * fits. On a real console the copy runs behind the game at DVD speed, so
 * titles create their small settings and profile files there long before
 * the cache is full; here the copy can finish first, and Brothers in Arms
 * then cannot write a new profile's INI. Pre-sizing a cache file past the
 * last 1/64 of the volume (16 MiB at most) therefore fails as if the
 * volume were full; ordinary writes may still use that space. */
static bool cache_room(const struct hdd_file *f, uint32_t size)
{
    uint32_t number = f->part->number;
    if (number < 3 || number > 5 || size <= f->entry.size) {
        return true;
    }
    struct fatx_volume *v = &f->part->volume;
    uint32_t cb = v->sectors_per_cluster * 512u, free;
    uint32_t have = f->entry.size / cb + (f->entry.size % cb != 0);
    uint32_t want = size / cb + (size % cb != 0);
    uint32_t reserve = v->cluster_count / 64;
    if (reserve > (16u << 20) / cb) {
        reserve = (16u << 20) / cb;
    }
    if (free_clusters(v, &free) != FATX_OK) {
        return true;
    }
    return free >= want - have && free - (want - have) >= reserve;
}

uint32_t xbox_hdd_set_information(uint32_t handle, void *iosb, const void *in,
                                  uint32_t bytes, uint32_t kind)
{
    struct io_status *io = iosb;
    take_lock();
    struct hdd_file *f = get(handle);
    uint32_t status;
    if (!f) {
        status = STATUS_INVALID_HANDLE;
    } else if (!in) {
        status = STATUS_INVALID_PARAMETER;
    } else if (f->raw) {
        if (kind == 14 && bytes >= 8 && *(const int64_t *)in >= 0) {
            f->position = (uint64_t)*(const int64_t *)in;
            status = STATUS_SUCCESS;
        } else {
            kprintf("  [kernel] raw disk set class %u not supported\n", kind);
            status = STATUS_INVALID_PARAMETER;
        }
    } else {
        switch (kind) {
        case 4:   /* FileBasicInformation: times and attributes kept as is */
            status = bytes >= 40 ? STATUS_SUCCESS : STATUS_INFO_LENGTH_MISMATCH;
            break;
        case 10:  /* FileRenameInformation */
            status = rename_file(f, in, bytes);
            if (status) {
                kprintf("  [kernel] FATX file rename failed: %08x\n", status);
            }
            break;
        case 13:  /* FileDispositionInformation */
            if (bytes < 1) {
                status = STATUS_INFO_LENGTH_MISMATCH;
            } else {
                f->delete_on_close = *(const uint8_t *)in != 0;
                status = STATUS_SUCCESS;
            }
            break;
        case 14:  /* FilePositionInformation */
            if (bytes < 8 || *(const int64_t *)in < 0) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                f->position = (uint64_t)*(const int64_t *)in;
                status = STATUS_SUCCESS;
            }
            break;
        case 19:  /* FileAllocationInformation */
        case 20:  /* FileEndOfFileInformation */
            if (bytes < 8 || *(const int64_t *)in < 0 ||
                *(const int64_t *)in > UINT32_MAX) {
                status = STATUS_INVALID_PARAMETER;
            } else if (kind == 19 &&
                       (uint64_t)*(const int64_t *)in >= f->entry.size) {
                status = STATUS_SUCCESS;     /* clusters are allocated on write */
            } else if (kind == 20 &&
                       !cache_room(f, (uint32_t)*(const int64_t *)in)) {
                status = STATUS_DISK_FULL;
            } else {
                uint32_t requested = (uint32_t)*(const int64_t *)in;
                uint32_t previous = f->entry.size;
                uint32_t start = timer_ticks();
                sched_set_storage_active(true);
                uint32_t valid = f->valid;
                status = fatx_status(fatx_set_size_lazy(&f->part->volume,
                                                        &f->entry, requested,
                                                        now()));
                sched_set_storage_active(false);
                uint32_t elapsed = timer_ticks() - start;
                if (elapsed >= 1000) {
                    kprintf("  [kernel] FATX resize %08x class=%u %u -> %u bytes "
                            "took %u ms (status %08x)\n", handle, kind, previous,
                            requested, elapsed, status);
                }
                if (status == STATUS_SUCCESS) {
                    update_open_entries(f->part, &f->entry);
                    set_valid(f->part, &f->entry, valid);
                }
            }
            break;
        default:
            kprintf("  [kernel] hard disk set class %u not supported\n", kind);
            status = STATUS_INVALID_INFO_CLASS;
            break;
        }
    }
    drop_lock();
    return finish(io, status, 0);
}

uint32_t xbox_hdd_query_volume(uint32_t handle, void *iosb, void *out,
                               uint32_t room, uint32_t kind)
{
    struct io_status *io = iosb;
    take_lock();
    struct hdd_file *f = get(handle);
    uint32_t status;
    if (!f) {
        status = finish(io, STATUS_INVALID_HANDLE, 0);
    } else if (f->raw) {
        status = finish(io, STATUS_INVALID_PARAMETER, 0);
    } else {
        struct fatx_volume *v = &f->part->volume;
        uint32_t free = 0;
        int result = (kind == 3 || kind == 7) ? free_clusters(v, &free) :
                                                FATX_OK;
        if (result != FATX_OK) {
            status = finish(io, fatx_status(result), 0);
        } else switch (kind) {
        case 1: { /* FileFsVolumeInformation, empty label */
            const uint8_t volume[17] = {0};
            status = copy_out(io, out, room, volume, sizeof volume);
            break;
        }
        case 3: { /* FileFsSizeInformation */
            struct { uint64_t total, available; uint32_t sectors, bytes; } size =
                {v->cluster_count, free, v->sectors_per_cluster, 512};
            status = copy_out(io, out, room, &size, sizeof size);
            break;
        }
        case 4: { /* FileFsDeviceInformation: FILE_DEVICE_DISK */
            const uint32_t device[] = {7, 0};
            status = copy_out(io, out, room, device, sizeof device);
            break;
        }
        case 5: { /* FileFsAttributeInformation */
            const struct { uint32_t flags, max_component, name_length;
                           char name[4]; } fs = {0x2, FATX_NAME_MAX, 4, {'F', 'A', 'T', 'X'}};
            status = copy_out(io, out, room, &fs, sizeof fs);
            break;
        }
        case 7: { /* FileFsFullSizeInformation */
            struct { uint64_t total, caller_available, available;
                     uint32_t sectors, bytes; } full =
                {v->cluster_count, free, free, v->sectors_per_cluster, 512};
            status = copy_out(io, out, room, &full, sizeof full);
            break;
        }
        default:
            status = finish(io, STATUS_INVALID_INFO_CLASS, 0);
            break;
        }
    }
    drop_lock();
    return status;
}

static bool wildcard(const struct ansi_string *pattern, const char *name,
                     uint32_t length)
{
    if (!pattern || !pattern->length ||
        (pattern->length == 1 && pattern->buffer[0] == '*') ||
        (pattern->length == 3 && pattern->buffer[0] == '*' &&
         pattern->buffer[1] == '.' && pattern->buffer[2] == '*')) {
        return true;
    }
    uint32_t p = 0, n = 0, star = UINT32_MAX, retry = 0;
    while (n < length) {
        unsigned ch = p < pattern->length ? (uint8_t)pattern->buffer[p] : 0;
        if (ch == '*') {
            star = ++p;
            retry = n;
        } else if (ch == '?' ||
                   (ch && fold(ch) == fold((uint8_t)name[n]))) {
            p++;
            n++;
        } else if (star != UINT32_MAX) {
            p = star;
            n = ++retry;
        } else {
            return false;
        }
    }
    while (p < pattern->length && pattern->buffer[p] == '*') {
        p++;
    }
    return p == pattern->length;
}

uint32_t xbox_hdd_query_directory(uint32_t handle, void *iosb, void *output,
                                  uint32_t room, uint32_t information_class,
                                  const void *pattern_string, uint8_t restart)
{
    struct io_status *io = iosb;
    struct directory_information *out = output;
    const struct ansi_string *pattern = pattern_string;
    take_lock();
    struct hdd_file *f = get(handle);
    uint32_t status;
    if (!f) {
        status = finish(io, STATUS_INVALID_HANDLE, 0);
    } else if (f->raw || !(f->entry.attributes & FATX_ATTR_DIRECTORY)) {
        status = finish(io, STATUS_NOT_A_DIRECTORY, 0);
    } else if (information_class != 1 || !out) {
        status = finish(io, information_class != 1 ? STATUS_NOT_SUPPORTED :
                                                     STATUS_INVALID_PARAMETER, 0);
    } else {
        status = xbox_directory_pattern(&f->pattern, pattern);
        if (status) {
            drop_lock();
            return finish(io, status, 0);
        }
        if (restart) {
            f->next_index = 0;
        }
        status = finish(io, STATUS_NO_MORE_FILES, 0);
        for (;;) {
            char name[FATX_NAME_MAX];
            uint32_t length, index = f->next_index;
            struct fatx_entry e;
            int result = fatx_next_entry(&f->part->volume, &f->entry, &index,
                                         name, &length, &e);
            if (result == FATX_NOT_FOUND) {
                break;
            }
            if (result != FATX_OK) {
                status = finish(io, fatx_status(result), 0);
                break;
            }
            if (!wildcard(f->pattern, name, length)) {
                f->next_index = index;
                continue;
            }
            uint32_t bytes = offsetof(struct directory_information, name) + length;
            if (room < bytes) {
                status = finish(io, STATUS_BUFFER_TOO_SMALL, 0);
                break;
            }
            f->next_index = index;
            bool dir = e.attributes & FATX_ATTR_DIRECTORY;
            uint64_t cb = (uint64_t)f->part->volume.sectors_per_cluster * 512;
            *out = (struct directory_information){
                .index = index - 1,
                .timestamps = {nt_time(e.times[0]), nt_time(e.times[2]),
                               nt_time(e.times[1]), nt_time(e.times[1])},
                .size = dir ? 0 : e.size,
                .allocation = dir ? 0 : ((uint64_t)e.size + cb - 1) & ~(cb - 1),
                .attributes = nt_attributes(&e),
                .name_length = length,
            };
            for (uint32_t i = 0; i < length; i++) {
                out->name[i] = name[i];
            }
            status = finish(io, STATUS_SUCCESS, bytes);
            break;
        }
    }
    drop_lock();
    return status;
}

/* ---- device control -------------------------------------------------------------
 * IOCTL_DISK_GET_DRIVE_GEOMETRY and IOCTL_DISK_GET_PARTITION_INFO, with
 * the DISK_GEOMETRY and PARTITION_INFORMATION layouts from the public
 * Windows DDK. A partition reports itself as one long track of 512-byte
 * sectors; the raw disk (Partition0) reports the whole drive. */

bool xbox_hdd_device_control(uint32_t handle, uint32_t code, void *out,
                             uint32_t out_len, uint32_t *status,
                             uint32_t *information)
{
    take_lock();
    struct hdd_file *f = get(handle);
    if (!f) {
        drop_lock();
        return false;
    }
    uint32_t number = f->part->number;
    uint64_t start = f->raw ? f->raw_start : xbox_hdd_partitions[number].start;
    uint64_t sectors = f->raw ? f->raw_sectors : f->part->volume.sector_count;
    *information = 0;
    switch (code) {
    case 0x00070000u: { /* IOCTL_DISK_GET_DRIVE_GEOMETRY */
        struct { uint64_t cylinders; uint32_t media, tracks, sectors, bytes; }
            g = {sectors, 12 /* FixedMedia */, 1, 1, 512};
        if (!out || out_len < sizeof g) {
            *status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        for (uint32_t i = 0; i < sizeof g; i++) {
            ((uint8_t *)out)[i] = ((const uint8_t *)&g)[i];
        }
        *information = sizeof g;
        *status = STATUS_SUCCESS;
        break;
    }
    case 0x00074004u: { /* IOCTL_DISK_GET_PARTITION_INFO */
        struct { uint64_t offset, length; uint32_t hidden, number;
                 uint8_t type, boot, recognized, rewrite; uint32_t pad; }
            p = {start * 512, sectors * 512, 0, number, number ? 0xE0 : 0,
                 0, (uint8_t)(number != 0), 0, 0};
        if (!out || out_len < sizeof p) {
            *status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        for (uint32_t i = 0; i < sizeof p; i++) {
            ((uint8_t *)out)[i] = ((const uint8_t *)&p)[i];
        }
        *information = sizeof p;
        *status = STATUS_SUCCESS;
        break;
    }
    default:
        drop_lock();
        return false;
    }
    drop_lock();
    return true;
}

/* NtFsControlFile: FSCTL_LOCK_VOLUME (0x90018), FSCTL_UNLOCK_VOLUME
 * (0x9001C) and FSCTL_DISMOUNT_VOLUME (0x90020), from the public Windows
 * DDK. Dismount forgets the mounted FATX state. */
bool xbox_hdd_fs_control(uint32_t handle, uint32_t code, uint32_t *status)
{
    take_lock();
    struct hdd_file *f = get(handle);
    bool handled = f && (code == 0x00090018u || code == 0x0009001Cu ||
                         code == 0x00090020u);
    if (handled) {
        if (code == 0x00090020u) {
            unmount(f->part->number);
            kprintf("  [kernel] partition %u dismounted\n", f->part->number);
        }
        *status = STATUS_SUCCESS;
    }
    drop_lock();
    return handled;
}

/* ---- drive letter links ------------------------------------------------------ */

/* IoCreateSymbolicLink(\??\X:, \Device\Harddisk0\PartitionN[\dir]). Returns
 * false if this isn't a hard disk link, so the caller can try the disc. */
bool xbox_hdd_create_link(const void *name_string, const void *target_string,
                          uint32_t *status)
{
    const struct ansi_string *name = name_string, *target = target_string;
    uint32_t number, rest;
    char letter;
    if (!name || !target || !name->buffer || !target->buffer ||
        !device_path(target->buffer, target->length, &number, &rest) ||
        !drive_path(name->buffer, name->length, &letter, &rest) ||
        rest != name->length) {
        return false;
    }
    device_path(target->buffer, target->length, &number, &rest);
    uint32_t sub = target->length - rest;
    take_lock();
    if (find_link(letter) >= 0) {
        *status = STATUS_OBJECT_NAME_COLLISION;
    } else if (sub > sizeof links[0].path) {
        *status = STATUS_OBJECT_NAME_INVALID;
    } else {
        int i = find_link(0);
        if (i < 0) {
            *status = STATUS_TOO_MANY_OPENED_FILES;
        } else {
            links[i].letter = letter;
            links[i].partition = (uint8_t)number;
            links[i].length = (uint16_t)sub;
            for (uint32_t j = 0; j < sub; j++) {
                links[i].path[j] = target->buffer[rest + j];
            }
            *status = STATUS_SUCCESS;
        }
    }
    drop_lock();
    return true;
}

bool xbox_hdd_delete_link(const void *name_string, uint32_t *status)
{
    const struct ansi_string *name = name_string;
    uint32_t rest;
    char letter;
    if (!name || !name->buffer ||
        !drive_path(name->buffer, name->length, &letter, &rest) ||
        rest != name->length) {
        return false;
    }
    take_lock();
    int i = find_link(letter);
    if (i >= 0) {
        links[i].letter = 0;
        *status = STATUS_SUCCESS;
    }
    drop_lock();
    return i >= 0;
}

uint16_t xbox_hdd_link_target(const void *name_string, char *target)
{
    static const char prefix[] = "\\Device\\Harddisk0\\Partition";
    const struct ansi_string *name = name_string;
    uint32_t rest;
    char letter;
    if (!name || !name->buffer ||
        !drive_path(name->buffer, name->length, &letter, &rest) ||
        rest != name->length) {
        return 0;
    }
    _Static_assert(sizeof prefix + sizeof links[0].path <= XBOX_HDD_LINK_TARGET_MAX,
                   "drive link target buffer is too small");
    uint16_t length = 0;
    take_lock();
    int i = find_link(letter);
    if (i >= 0) {
        __builtin_memcpy(target, prefix, sizeof prefix - 1);
        target[sizeof prefix - 1] = '0' + links[i].partition;
        __builtin_memcpy(target + sizeof prefix, links[i].path, links[i].length);
        length = sizeof prefix + links[i].length;
    }
    drop_lock();
    return length;
}

void xbox_hdd_reset(void)
{
    take_lock();
    for (int i = 0; i < file_capacity; i++) {
        kfree(files[i].pattern);
    }
    kfree(files);
    files = NULL;
    file_capacity = 0;
    for (int i = 0; i < MAX_LINKS; i++) {
        links[i].letter = 0;
    }
    drop_lock();
}

