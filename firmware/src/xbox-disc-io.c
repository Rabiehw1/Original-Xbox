/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox NT file ABI from XboxDev/nxdk's xboxkrnl.h. */
#include "xbox-disc-io.h"
#include "xbox-thread.h"
#include "xbox-sync.h"
#include "xdvdfs.h"
#include "ata.h"
#include "console.h"
#include "cpu.h"
#include "mm.h"
#include "fatx.h"
#include "xbox-io-trace.h"
#include "xbox-kernel.h"
#include "kapi.h"
#include <stddef.h>

#define STDCALL __attribute__((stdcall))
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_INVALID_HANDLE 0xc0000008u
#define STATUS_OBJECT_NAME_NOT_FOUND 0xc0000034u
#define STATUS_NO_MEDIA_IN_DEVICE 0xc0000013u
#define STATUS_IO_DEVICE_ERROR 0xc0000185u
#define STATUS_END_OF_FILE 0xc0000011u
#define STATUS_TOO_MANY_OPENED_FILES 0xc000011fu
#define STATUS_NO_MORE_FILES 0x80000006u
#define STATUS_BUFFER_TOO_SMALL 0xc0000023u
#define STATUS_FILE_IS_A_DIRECTORY 0xc00000bau
#define STATUS_NOT_A_DIRECTORY 0xc0000103u
#define STATUS_ACCESS_DENIED 0xc0000022u
#define STATUS_INVALID_INFO_CLASS 0xc0000003u
#define STATUS_MEDIA_WRITE_PROTECTED 0xc00000a2u
#define STATUS_OBJECT_NAME_COLLISION 0xc0000035u
#define STATUS_SHARING_VIOLATION 0xc0000043u
#define READ_ACCESS 0x801200a9u
#define WRITE_ACCESS 0x40000116u
#define DISC_OPEN_OPTIONS 0x4077u
#define FILE_OPEN_FOR_FREE_SPACE_QUERY 0x00800000u
#define LINK_HANDLE_BASE 0x44440000u
#define HANDLE_BASE 0x43440000u

struct ansi_string {
    uint16_t length, capacity;
    const char *buffer;
};

struct object_attributes {
    uint32_t root;
    const struct ansi_string *name;
    uint32_t flags;
};

struct io_status {
    uint32_t result, bytes;
};

static uint32_t disc_blocks;
static struct kapi_mutex disc_handles_lock;
struct disc_handle {
    uint32_t handle, access, share, options;
    uint64_t position;
    bool directory;
    unsigned partition;
    uint32_t directory_cluster;
    struct fatx_save save;
    uint32_t entries_seen;
    unsigned pending;
    uint16_t nodes[64];
    struct xdvdfs_file file;
};
static struct disc_handle files[16];
static uint16_t next_handle;
static bool drive_link;
static uint32_t link_handles[8];
static const char disc_target[] = "\\Device\\CdRom0";


void xbox_disc_set_media(uint32_t blocks)
{
    disc_blocks = blocks;
    drive_link = blocks != 0;
    for (unsigned i = 0; i < sizeof(link_handles) / sizeof(link_handles[0]); i++) {
        link_handles[i] = 0;
    }
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        files[i].handle = 0;
    }
}

static unsigned prefix(const struct ansi_string *name, const char *start)
{
    unsigned i = 0;
    for (; start[i]; i++) {
        if (i == name->length) {
            return 0;
        }
        unsigned ch = (uint8_t)name->buffer[i];
        if (ch >= 'A' && ch <= 'Z') {
            ch += 'a' - 'A';
        }
        if (ch != (unsigned)start[i]) {
            return 0;
        }
    }
    return i;
}

static bool valid_name(const struct ansi_string *name)
{
    return name && name->buffer && name->length <= name->capacity;
}

/* A device prefix must end at the name or at a path separator. */
static unsigned device_prefix(const struct ansi_string *name, const char *device)
{
    unsigned count = prefix(name, device);
    if (count && count < name->length &&
        name->buffer[count] != '\\' && name->buffer[count] != '/') {
        return 0;
    }
    return count;
}

static unsigned drive_prefix(const struct ansi_string *name)
{
    unsigned count = device_prefix(name, "\\??\\d:");
    if (!count) {
        count = device_prefix(name, "\\dosdevices\\d:");
    }
    return count ? count : device_prefix(name, "d:");
}

/* Stock Xbox hard-drive partitions. */
static const struct hdd_partition {
    const char *device, *drive, *dos, *alias;
    uint32_t start, sectors;
} hdd_partitions[] = {
    {"\\device\\harddisk0\\partition1", "e:", "\\??\\e:", "\\dosdevices\\e:",
     0xabe80000u / ATA_SECTOR_SIZE, 0x1312d6000ull / ATA_SECTOR_SIZE},
    {"\\device\\harddisk0\\partition3", "x:", "\\??\\x:", "\\dosdevices\\x:",
     0x00080000u / ATA_SECTOR_SIZE, 0x2ee00000u / ATA_SECTOR_SIZE},
    {"\\device\\harddisk0\\partition4", "y:", "\\??\\y:", "\\dosdevices\\y:",
     0x2ee80000u / ATA_SECTOR_SIZE, 0x2ee00000u / ATA_SECTOR_SIZE},
    {"\\device\\harddisk0\\partition5", "z:", "\\??\\z:", "\\dosdevices\\z:",
     0x5dc80000u / ATA_SECTOR_SIZE, 0x2ee00000u / ATA_SECTOR_SIZE},
};

static unsigned hdd_path(const struct ansi_string *name, unsigned *skip)
{
    for (unsigned i = 0; i < sizeof(hdd_partitions) / sizeof(hdd_partitions[0]); i++) {
        const struct hdd_partition *p = &hdd_partitions[i];
        const char *const aliases[] = {p->device, p->drive, p->dos, p->alias};
        for (unsigned n = 0; n < sizeof(aliases) / sizeof(aliases[0]); n++) {
            *skip = device_prefix(name, aliases[n]);
            if (*skip) {
                return i + 1;
            }
        }
    }
    return 0;
}

static int hdd_read_sector(void *context, uint32_t lba, void *buffer)
{
    uint32_t start = *(const uint32_t *)context;
    return ata_read_sectors(start + lba, 1, buffer) == ATA_OK ? 0 : -1;
}

static int hdd_write_sector(void *context, uint32_t lba, const void *buffer)
{
    uint32_t start = *(const uint32_t *)context;
    return ata_write_sector(start + lba, buffer) == ATA_OK ? 0 : -1;
}

static struct disc_handle *get_file(uint32_t handle);

bool xbox_disc_is_handle(uint32_t handle)
{
    struct disc_handle *file = get_file(handle);
    return file && !file->partition;
}

static struct disc_handle *get_file(uint32_t handle)
{
    struct disc_handle *file = &files[handle & 15];
    return handle && file->handle == handle ? file : NULL;
}

static uint32_t finish_io(struct io_status *io, uint32_t code, uint32_t bytes)
{
    if (io) {
        io->result = code;
        io->bytes = bytes;
    }
    return code;
}

enum { TRACE_PATH_CAPACITY = 129 };

static const char *trace_open_path(const struct object_attributes *object,
                                   char path[TRACE_PATH_CAPACITY], uint32_t *root)
{
    const char *suffix = " (unreadable)";
    path[0] = 0;
    *root = 0;
    uint32_t flags = cpu_irq_save();
    if (object && mm_ram_range_present((uintptr_t)object, sizeof(*object))) {
        *root = object->root;
        const struct ansi_string *name = object->name;
        if (name && mm_ram_range_present((uintptr_t)name, sizeof(*name)) &&
            valid_name(name)) {
            unsigned length = name->length;
            if (length >= TRACE_PATH_CAPACITY) {
                length = TRACE_PATH_CAPACITY - 1;
            }
            if (!length || mm_ram_range_present((uintptr_t)name->buffer, length)) {
                for (unsigned i = 0; i < length; i++) {
                    unsigned char ch = name->buffer[i];
                    path[i] = ch >= 32 && ch < 127 ? ch : '?';
                }
                path[length] = 0;
                suffix = length < name->length ? " (truncated)" : "";
            }
        }
    }
    cpu_irq_restore(flags);
    return suffix;
}

static void trace_unsupported_open(const struct object_attributes *object,
                                   uint32_t options, const char *reason)
{
    char path[TRACE_PATH_CAPACITY];
    uint32_t root;
    const char *suffix = trace_open_path(object, path, &root);
    kprintf("  [kernel] File open rejected: reason=%s options=%08x "
            "root=%08x path=%s%s\n", reason, options, root, path, suffix);
}

static uint32_t open_file_locked(uint32_t *handle, uint32_t access,
                                  const struct object_attributes *object,
                                  struct io_status *io, uint32_t share,
                                  uint32_t options, bool create_directory)
{
    if (!handle || !io || !object || !valid_name(object->name) ||
        (share & ~7u) || (options & 0x41u) == 0x41u) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    unsigned skip = 0;
    struct disc_handle *root = object->root ? get_file(object->root) : NULL;
    unsigned partition = object->root ? (root ? root->partition : 0) :
                                         hdd_path(object->name, &skip);
    if (access & (partition ? 0x100d0000u : 0x500d0116u)) {
        return finish_io(io, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }
    uint32_t supported_options = DISC_OPEN_OPTIONS;
    if (partition) {
        supported_options |= FILE_OPEN_FOR_FREE_SPACE_QUERY;
    }
    uint32_t supported_access = READ_ACCESS | (partition ? WRITE_ACCESS : 0);
    if ((access & ~supported_access) || (options & ~supported_options)) {
        trace_unsupported_open(object, options, access & ~supported_access ?
                               "unsupported access" : "unsupported options");
        return finish_io(io, STATUS_NOT_SUPPORTED, 0);
    }
    if (!disc_blocks && !partition) {
        return finish_io(io, STATUS_NO_MEDIA_IN_DEVICE, 0);
    }
    const struct ansi_string *name = object->name;
    if (object->root) {
        if (!root) {
            return finish_io(io, STATUS_INVALID_HANDLE, 0);
        }
        if (!root->directory) {
            return finish_io(io, STATUS_NOT_A_DIRECTORY, 0);
        }
        if (!name->length || name->buffer[0] == '\\' || name->buffer[0] == '/') {
            return finish_io(io, STATUS_INVALID_PARAMETER, 0);
        }
    } else if (!partition) {
        skip = device_prefix(name, "\\device\\cdrom0");
        if (!skip && drive_link) {
            skip = drive_prefix(name);
        }
        if (!skip) {
            return finish_io(io, STATUS_OBJECT_NAME_NOT_FOUND, 0);
        }
    }

    unsigned i = 0;
    while (i < sizeof(files) / sizeof(files[0]) && files[i].handle) {
        i++;
    }
    if (i == sizeof(files) / sizeof(files[0])) {
        return finish_io(io, STATUS_TOO_MANY_OPENED_FILES, 0);
    }
    struct disc_handle *file = &files[i];
    file->partition = partition;
    uint32_t information = 1; /* FILE_OPENED */
    if (partition) {
        const struct hdd_partition *p = &hdd_partitions[partition - 1];
        uint32_t capacity = ata_sector_count();
        struct fatx_volume volume;
        uint32_t start = p->start;
        int status = capacity >= start + p->sectors ?
                     fatx_mount(&volume, p->sectors, hdd_read_sector, &start) : FATX_INVALID;
        if (status != FATX_OK) {
            kprintf("  [kernel] FATX volume %s unavailable (mount=%d)\n", p->drive, status);
            return finish_io(io, status == FATX_IO ? STATUS_IO_DEVICE_ERROR :
                             STATUS_NO_MEDIA_IN_DEVICE, 0);
        }
        uint32_t first = root ? root->directory_cluster : 0;
        const char *path = name->buffer + skip;
        unsigned length = name->length - skip;
        file->directory = !(options & 0x40);
        if (file->directory) {
            status = fatx_open_directory(&volume, first, path, length,
                                         create_directory && (options & 1) ?
                                         hdd_write_sector : NULL,
                                         &file->directory_cluster);
            if (!(options & 1) &&
                (status == FATX_NOT_DIRECTORY || status == FATX_NOT_FOUND)) {
                file->directory = false;
            }
        }
        if (!file->directory) {
            status = fatx_open_save(&volume, first, path, length,
                                    create_directory ? hdd_write_sector : NULL,
                                    &file->save);
        }
        switch (status) {
        case 1: information = 2; break; /* FILE_CREATED */
        case FATX_OK: break;
        case FATX_NOT_FOUND: return finish_io(io, STATUS_OBJECT_NAME_NOT_FOUND, 0);
        case FATX_NOT_DIRECTORY: return finish_io(io, STATUS_NOT_A_DIRECTORY, 0);
        case FATX_IS_DIRECTORY: return finish_io(io, STATUS_FILE_IS_A_DIRECTORY, 0);
        case FATX_INVALID: return finish_io(io, STATUS_INVALID_PARAMETER, 0);
        case FATX_NO_SPACE: return finish_io(io, 0xc000007fu, 0); /* STATUS_DISK_FULL */
        default: return finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
        }
        file->file = (struct xdvdfs_file){0};
        if (!file->directory) {
            for (unsigned j = 0; j < sizeof(files) / sizeof(files[0]); j++) {
                const struct disc_handle *other = &files[j];
                if (other->handle && other->partition == partition && !other->directory &&
                    other->save.sector == file->save.sector &&
                    other->save.offset == file->save.offset) {
                    unsigned desired = ((access & 0x80000001u) ? 1 : 0) |
                                       ((access & WRITE_ACCESS) ? 2 : 0);
                    unsigned existing = ((other->access & 0x80000001u) ? 1 : 0) |
                                        ((other->access & WRITE_ACCESS) ? 2 : 0);
                    if ((desired & ~other->share) || (existing & ~share)) {
                        return finish_io(io, STATUS_SHARING_VIOLATION, 0);
                    }
                }
            }
        }
    } else {
        enum xdvdfs_result result =
            root ? xdvdfs_lookup_at(disc_blocks, &root->file, name->buffer, name->length,
                                    &file->file, &file->directory) :
                   xdvdfs_lookup(disc_blocks, name->buffer + skip, name->length - skip,
                                 &file->file, &file->directory);
        if (result != XDVDFS_OK) {
            uint32_t code = result == XDVDFS_NO_TITLE ? STATUS_OBJECT_NAME_NOT_FOUND :
                                                       STATUS_IO_DEVICE_ERROR;
            return finish_io(io, code, 0);
        }
    }
    if ((options & 1) && !file->directory) {
        return finish_io(io, STATUS_NOT_A_DIRECTORY, 0);
    }
    if ((options & 0x40) && file->directory) {
        return finish_io(io, STATUS_FILE_IS_A_DIRECTORY, 0);
    }
    file->pending = file->directory && file->file.size ? 1 : 0;
    file->entries_seen = 0;
    file->nodes[0] = 0;
    /* Extent identity is sufficient for nonempty read-only files. Empty
     * files can share an extent, so avoid conflating their share modes. */
    for (unsigned j = 0; file->file.size && j < sizeof(files) / sizeof(files[0]); j++) {
        const struct disc_handle *other = &files[j];
        if (other->handle && other->directory == file->directory &&
            file->file.lba == other->file.lba && file->file.size == other->file.size &&
            (((access & 0x80000021u) && !(other->share & 1)) ||
             ((other->access & 0x80000021u) && !(share & 1)))) {
            return finish_io(io, STATUS_SHARING_VIOLATION, 0);
        }
    }
    file->position = 0;
    file->access = access;
    file->share = share;
    file->options = options;
    files[i].handle = HANDLE_BASE | ((uint32_t)++next_handle << 4 & 0xffffu) | i;
    *handle = files[i].handle;
    return finish_io(io, 0, information);
}

static uint32_t close_file_locked(uint32_t handle)
{
    uint32_t status;
    if (xbox_thread_close(handle, &status) || xbox_sync_close(handle, &status)) {
        return status;
    }
    if ((handle & 0xffff0000u) == LINK_HANDLE_BASE) {
        uint32_t *link = &link_handles[handle & 7];
        if (*link != handle) {
            return STATUS_INVALID_HANDLE;
        }
        *link = 0;
        return 0;
    }
    unsigned i = handle & 15;
    if (!handle || files[i].handle != handle) {
        return STATUS_INVALID_HANDLE;
    }
    files[i].handle = 0;
    return 0;
}

static int mount_save(const struct disc_handle *file, struct fatx_volume *volume,
                      uint32_t *start, struct fatx_file *data)
{
    const struct hdd_partition *p = &hdd_partitions[file->partition - 1];
    *start = p->start;
    if (ata_sector_count() < p->start + p->sectors ||
        fatx_mount(volume, p->sectors, hdd_read_sector, start) != FATX_OK) {
        return FATX_IO;
    }
    return fatx_load_save(volume, &file->save, data);
}

static uint32_t read_file_locked(uint32_t handle, uint32_t event, void *apc,
                                  void *context, struct io_status *io, void *out,
                                  uint32_t size, const int64_t *offset)
{
    (void)context;
    unsigned i = handle & 15;
    if (!handle || files[i].handle != handle) {
        return finish_io(io, STATUS_INVALID_HANDLE, 0);
    }
    if (event || apc) {
        return finish_io(io, STATUS_NOT_SUPPORTED, 0);
    }
    if (!io || (size && !out) ||
        (offset && (*offset < -2 || *offset == -1))) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    if (files[i].directory) {
        return finish_io(io, STATUS_FILE_IS_A_DIRECTORY, 0);
    }
    if (!(files[i].access & 0x80000001u)) {
        return finish_io(io, STATUS_ACCESS_DENIED, 0);
    }
    uint64_t pos = offset && *offset != -2 ? (uint64_t)*offset : files[i].position;
    if (!size) {
        return finish_io(io, 0, 0);
    }
    struct fatx_volume volume;
    struct fatx_file data;
    uint32_t start, file_size = files[i].file.size;
    if (files[i].partition) {
        if (mount_save(&files[i], &volume, &start, &data) != FATX_OK) {
            return finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
        }
        file_size = data.size;
    }
    if (pos >= file_size) {
        return finish_io(io, STATUS_END_OF_FILE, 0);
    }
    uint32_t left = file_size - pos;
    if (size > left) {
        size = left;
    }
    bool read_ok = files[i].partition ? fatx_read(&data, pos, out, size) == FATX_OK :
                   xdvdfs_read(&files[i].file, pos, out, size) == XBE_READ_OK;
    if (!read_ok) {
        return finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
    }
    files[i].position = pos + size;
    return finish_io(io, 0, size);
}

static uint32_t write_file_locked(uint32_t handle, uint32_t event, void *apc,
                                  struct io_status *io, const void *input,
                                  uint32_t length, const int64_t *offset)
{
    struct disc_handle *file = get_file(handle);
    if (!file) {
        return finish_io(io, STATUS_INVALID_HANDLE, 0);
    }
    if (!file->partition) {
        return finish_io(io, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }
    if (file->directory) {
        return finish_io(io, STATUS_FILE_IS_A_DIRECTORY, 0);
    }
    if (!(file->access & 0x40000006u)) {
        return finish_io(io, STATUS_ACCESS_DENIED, 0);
    }
    if (event || apc) {
        return finish_io(io, STATUS_NOT_SUPPORTED, 0);
    }
    if (!io || (length && !input) || (offset && *offset < -2)) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    struct fatx_volume volume;
    struct fatx_file data;
    uint32_t start;
    if (mount_save(file, &volume, &start, &data) != FATX_OK) {
        return finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
    }
    uint64_t pos = offset && *offset >= 0 ? (uint64_t)*offset : file->position;
    if ((offset && *offset == -1) || !(file->access & 0x40000002u)) {
        pos = data.size;
    }
    if (pos > data.size || length > UINT32_MAX - pos) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    int result = fatx_write_save(&volume, &file->save, pos, input, length,
                                 hdd_write_sector);
    if (result != FATX_OK) {
        return finish_io(io, result == FATX_NO_SPACE ? 0xc000007fu :
                         STATUS_IO_DEVICE_ERROR, 0);
    }
    file->position = pos + length;
    return finish_io(io, 0, length);
}

static uint32_t __attribute__((noinline)) STDCALL write_file(
    uint32_t handle, uint32_t event, void *apc, void *context, struct io_status *io,
    const void *input, uint32_t length, const int64_t *offset)
{
    (void)context;
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = write_file_locked(handle, event, apc, io, input, length, offset);
    kapi_mutex_unlock(&disc_handles_lock);
    XBOX_IO_TRACE("WriteFile", handle, length, status, status == 0 ? io->bytes : 0);
    return status;
}

struct directory_information {
    uint32_t next, index;
    uint64_t timestamps[4], size, allocation;
    uint32_t attributes, name_length;
    char name[];
};

_Static_assert(offsetof(struct directory_information, name) == 64,
               "Xbox FILE_DIRECTORY_INFORMATION ABI");

static unsigned fold(unsigned ch)
{
    return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch;
}

static bool match_name(const struct ansi_string *pattern, const struct xdvdfs_entry *entry)
{
    if (!pattern || (pattern->length == 1 && pattern->buffer[0] == '*') ||
        (pattern->length == 3 && pattern->buffer[0] == '*' &&
         pattern->buffer[1] == '.' && pattern->buffer[2] == '*')) {
        return true;
    }
    unsigned p = 0, n = 0, star = UINT32_MAX, retry = 0;
    while (n < entry->length) {
        unsigned ch = p < pattern->length ? (uint8_t)pattern->buffer[p] : 0;
        if (ch == '*') {
            star = ++p;
            retry = n;
        } else if (ch == '?' || (ch && fold(ch) == fold((uint8_t)entry->name[n]))) {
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

static uint32_t query_directory_locked(uint32_t handle, uint32_t event, void *apc,
                                        void *context, struct io_status *io,
                                        struct directory_information *out,
                                        uint32_t size, uint32_t information_class,
                                        const struct ansi_string *pattern,
                                        uint8_t restart)
{
    (void)context;
    struct disc_handle *file = &files[handle & 15];
    if (!handle || file->handle != handle) {
        return finish_io(io, STATUS_INVALID_HANDLE, 0);
    }
    if (!file->directory) {
        return finish_io(io, STATUS_NOT_A_DIRECTORY, 0);
    }
    if (event || apc || information_class != 1) {
        return finish_io(io, STATUS_NOT_SUPPORTED, 0);
    }
    if (!io || !out || (pattern && (!pattern->buffer ||
        pattern->length > pattern->capacity || pattern->length > 255))) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    if (restart) {
        file->entries_seen = 0;
        file->pending = file->file.size ? 1 : 0;
        file->nodes[0] = 0;
    }
    while (file->pending) {
        struct xdvdfs_entry entry;
        uint16_t index = file->nodes[file->pending - 1];
        if (file->entries_seen >= 65536 ||
            xdvdfs_read_entry(disc_blocks, &file->file, index, &entry) != XDVDFS_OK) {
            return finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
        }
        bool match = match_name(pattern, &entry);
        uint32_t bytes = offsetof(struct directory_information, name) + entry.length;
        if (match && size < bytes) {
            return finish_io(io, STATUS_BUFFER_TOO_SMALL, 0);
        }
        unsigned children = (entry.children[0] != 0) + (entry.children[1] != 0);
        if (file->pending - 1 + children > sizeof(file->nodes) / sizeof(file->nodes[0])) {
            return finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
        }
        file->pending--;
        file->entries_seen++;
        for (int child = 1; child >= 0; child--) {
            if (entry.children[child]) {
                file->nodes[file->pending++] = entry.children[child];
            }
        }
        if (match) {
            *out = (struct directory_information){
                .index = index,
                .size = entry.attributes & 0x10 ? 0 : entry.file.size,
                .allocation = entry.attributes & 0x10 ? 0 :
                              ((uint64_t)entry.file.size + 2047u) & ~2047ull,
                .attributes = entry.attributes,
                .name_length = entry.length,
            };
            for (unsigned n = 0; n < entry.length; n++) {
                out->name[n] = entry.name[n];
            }
            return finish_io(io, 0, bytes);
        }
    }
    return finish_io(io, STATUS_NO_MORE_FILES, 0);
}

static uint32_t __attribute__((noinline)) STDCALL open_file(uint32_t *handle, uint32_t access,
    const struct object_attributes *object, struct io_status *io,
    uint32_t share, uint32_t options)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = open_file_locked(handle, access, object, io, share, options, false);
    kapi_mutex_unlock(&disc_handles_lock);
    XBOX_IO_TRACE("OpenFile", result == 0 ? *handle : 0, access,
                  result, result == 0 ? io->bytes : 0);
    return result;
}

static uint32_t STDCALL close_file(uint32_t handle)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = close_file_locked(handle);
    kapi_mutex_unlock(&disc_handles_lock);
    return result;
}

static uint32_t __attribute__((noinline)) STDCALL read_file(uint32_t handle, uint32_t event, void *apc,
    void *context, struct io_status *io, void *out, uint32_t size,
    const int64_t *offset)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = read_file_locked(handle, event, apc, context, io, out, size, offset);
    kapi_mutex_unlock(&disc_handles_lock);
    XBOX_IO_TRACE("ReadFile", handle, size,
                  result, result == 0 ? io->bytes : 0);
    return result;
}

static uint32_t STDCALL query_directory(uint32_t handle, uint32_t event, void *apc,
    void *context, struct io_status *io, struct directory_information *out,
    uint32_t size, uint32_t information_class, const struct ansi_string *pattern,
    uint8_t restart)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = query_directory_locked(handle, event, apc, context, io, out, size, information_class,
                                     pattern, restart);
    kapi_mutex_unlock(&disc_handles_lock);
    return result;
}

static uint32_t __attribute__((noinline)) STDCALL create_file(uint32_t *handle, uint32_t access,
    const struct object_attributes *object, struct io_status *io,
    const int64_t *allocation, uint32_t attributes, uint32_t share,
    uint32_t disposition, uint32_t options)
{
    uint32_t status;
    bool missing = false;
    if (disposition > 5 || (allocation && *allocation < 0)) {
        status = finish_io(io, STATUS_INVALID_PARAMETER, 0);
    } else if ((disposition != 1 && disposition != 3) || (options & 0x1000u)) {
        status = finish_io(io, STATUS_MEDIA_WRITE_PROTECTED, 0);
    } else {
        kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
        status = open_file_locked(handle, access, object, io, share, options, disposition == 3);
        kapi_mutex_unlock(&disc_handles_lock);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND && disposition == 3) {
            missing = true;
            status = finish_io(io, STATUS_MEDIA_WRITE_PROTECTED, 0);
        }
    }
    if (status & 0x80000000u) {
        char path[TRACE_PATH_CAPACITY];
        uint32_t root;
        const char *suffix = trace_open_path(object, path, &root);
        kprintf("  [kernel] CreateFile rejected: caller=%08x status=%08x "
                "access=%08x options=%08x disposition=%u share=%08x "
                "attributes=%08x root=%08x lookup-miss=%s path=%s%s\n",
                (uintptr_t)__builtin_return_address(0), status,
                access, options, disposition, share, attributes, root,
                missing ? "yes" : "no", path, suffix);
    }
    XBOX_IO_TRACE("CreateFile", status == 0 ? *handle : 0, disposition,
                  status, status == 0 ? io->bytes : 0);
    return status;
}

struct file_standard {
    uint64_t allocated, eof;
    uint32_t links;
    uint8_t delete_pending, directory, padding[2];
};

struct file_basic {
    uint64_t times[4];
    uint32_t attributes, padding;
};

_Static_assert(sizeof(struct file_standard) == 24, "Xbox FILE_STANDARD_INFORMATION");
_Static_assert(sizeof(struct file_basic) == 40, "Xbox FILE_BASIC_INFORMATION");

static uint32_t copy_information(struct io_status *io, void *out, uint32_t room,
                                  const void *value, uint32_t bytes)
{
    if (room < bytes) {
        return finish_io(io, STATUS_BUFFER_TOO_SMALL, 0);
    }
    if (!out || !io) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    for (uint32_t i = 0; i < bytes; i++) {
        ((uint8_t *)out)[i] = ((const uint8_t *)value)[i];
    }
    return finish_io(io, 0, bytes);
}

static uint32_t STDCALL query_information(uint32_t handle, struct io_status *io,
                                          void *out, uint32_t room, uint32_t kind)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    const struct disc_handle *file = get_file(handle);
    uint32_t status;
    if (!file) {
        status = finish_io(io, STATUS_INVALID_HANDLE, 0);
    } else {
        switch (kind) {
        case 4: { /* FileBasicInformation */
            struct file_basic basic = {.attributes = file->directory ? 0x11 : 0x21};
            status = copy_information(io, out, room, &basic, sizeof(basic));
            break;
        }
        case 5: { /* FileStandardInformation */
            uint64_t size = file->directory ? 0 : file->file.size;
            uint32_t cluster_bytes = ATAPI_BLOCK_SIZE;
            if (file->partition && !file->directory) {
                struct fatx_volume volume;
                struct fatx_file data;
                uint32_t start;
                if (mount_save(file, &volume, &start, &data) != FATX_OK) {
                    status = finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
                    break;
                }
                size = data.size;
                cluster_bytes = volume.sectors_per_cluster * FATX_SECTOR_SIZE;
            }
            struct file_standard standard = {
                .allocated = (size + cluster_bytes - 1) & ~(uint64_t)(cluster_bytes - 1),
                .eof = size, .links = 1, .directory = file->directory,
            };
            status = copy_information(io, out, room, &standard, sizeof(standard));
            break;
        }
        case 8: /* FileAccessInformation */
            status = copy_information(io, out, room, &file->access, sizeof(file->access));
            break;
        case 14: /* FilePositionInformation */
            status = copy_information(io, out, room, &file->position, sizeof(file->position));
            break;
        case 16: { /* FileModeInformation */
            uint32_t mode = file->options & 0x36;
            status = copy_information(io, out, room, &mode, sizeof(mode));
            break;
        }
        case 17: { /* FileAlignmentInformation; PIO supports byte offsets. */
            uint32_t alignment = 0;
            status = copy_information(io, out, room, &alignment, sizeof(alignment));
            break;
        }
        default:
            status = finish_io(io, STATUS_INVALID_INFO_CLASS, 0);
            break;
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

static uint32_t STDCALL set_information(uint32_t handle, struct io_status *io,
                                        const void *in, uint32_t bytes, uint32_t kind)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    struct disc_handle *file = get_file(handle);
    uint32_t status;
    if (!file) {
        status = STATUS_INVALID_HANDLE;
    } else if (kind == 10 || kind == 13 || kind == 19 || kind == 20 || kind == 4) {
        status = STATUS_MEDIA_WRITE_PROTECTED;
    } else if (kind != 14) {
        status = STATUS_INVALID_INFO_CLASS;
    } else if (file->directory) {
        status = STATUS_FILE_IS_A_DIRECTORY;
    } else if (!io || !in || bytes < sizeof(int64_t) || *(const int64_t *)in < 0) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        file->position = *(const int64_t *)in;
        status = 0;
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return finish_io(io, status, 0);
}

static uint32_t __attribute__((noinline)) STDCALL query_volume(uint32_t handle, struct io_status *io,
                                     void *out, uint32_t room, uint32_t kind)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status;
    struct disc_handle *file = get_file(handle);
    if (!file) {
        status = finish_io(io, STATUS_INVALID_HANDLE, 0);
    } else if (file->partition) {
        const struct hdd_partition *p = &hdd_partitions[file->partition - 1];
        uint32_t start = p->start, free;
        struct fatx_volume volume;
        if (kind != 3 && kind != 7) {
            status = finish_io(io, STATUS_INVALID_INFO_CLASS, 0);
        } else if (fatx_mount(&volume, p->sectors, hdd_read_sector, &start) != FATX_OK ||
                   fatx_count_free(&volume, &free) != FATX_OK) {
            status = finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
        } else if (kind == 3) {
            const struct {
                uint64_t total, free;
                uint32_t sectors, bytes;
            } size = {volume.cluster_count, free, volume.sectors_per_cluster, ATA_SECTOR_SIZE};
            status = copy_information(io, out, room, &size, sizeof(size));
        } else {
            const struct {
                uint64_t total, available, free;
                uint32_t sectors, bytes;
            } full = {volume.cluster_count, free, free, volume.sectors_per_cluster, ATA_SECTOR_SIZE};
            status = copy_information(io, out, room, &full, sizeof(full));
        }
        kprintf("  [kernel] FATX volume query drive=%s class=%u status=%08x\n",
                p->drive, kind, status);
    } else {
        switch (kind) {
        case 1: { /* FileFsVolumeInformation, with an empty label. */
            const uint8_t volume[17] = {0};
            status = copy_information(io, out, room, volume, sizeof(volume));
            break;
        }
        case 3: { /* FileFsSizeInformation */
            const struct {
                uint64_t total, free;
                uint32_t sectors, bytes;
            } size = {disc_blocks, 0, 1, ATAPI_BLOCK_SIZE};
            status = copy_information(io, out, room, &size, sizeof(size));
            break;
        }
        case 4: { /* FileFsDeviceInformation: CD-ROM, removable and read-only. */
            const uint32_t device[] = {2, 3};
            status = copy_information(io, out, room, device, sizeof(device));
            break;
        }
        case 5: { /* FileFsAttributeInformation */
            const struct {
                uint32_t flags, max_component, name_length;
                char name[sizeof("XDVDFS")];
            } fs = {0x80002, 255, sizeof("XDVDFS") - 1, "XDVDFS"};
            status = copy_information(io, out, room, &fs,
                                      3 * sizeof(uint32_t) + fs.name_length);
            break;
        }
        case 7: { /* FileFsFullSizeInformation */
            const struct {
                uint64_t total, available, free;
                uint32_t sectors, bytes;
            } full = {disc_blocks, 0, 0, 1, ATAPI_BLOCK_SIZE};
            status = copy_information(io, out, room, &full, sizeof(full));
            break;
        }
        default:
            status = finish_io(io, STATUS_INVALID_INFO_CLASS, 0);
            break;
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    XBOX_IO_TRACE("QueryVolume", handle, kind,
                  status, status == 0 ? io->bytes : 0);
    return status;
}

static uint32_t create_link_impl(const struct ansi_string *name,
                                    const struct ansi_string *target)
{
    if (!valid_name(name) || !valid_name(target)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (drive_prefix(name) != name->length || !name->length ||
        device_prefix(target, "\\device\\cdrom0") != target->length ||
        !target->length) {
        return STATUS_NOT_SUPPORTED;
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = drive_link ? STATUS_OBJECT_NAME_COLLISION : 0;
    drive_link = true;
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

static uint32_t delete_link_impl(const struct ansi_string *name)
{
    if (!valid_name(name)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (drive_prefix(name) != name->length || !name->length) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = drive_link ? 0 : STATUS_OBJECT_NAME_NOT_FOUND;
    drive_link = false;
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

static void trace_link(const char *operation, uint32_t caller, uint32_t status,
                       const struct ansi_string *name, const struct ansi_string *target)
{
    if (!xbox_in_title_image(caller)) {
        return;
    }
    char name_text[TRACE_PATH_CAPACITY], target_text[TRACE_PATH_CAPACITY];
    const struct object_attributes name_object = {.name = name};
    uint32_t unused;
    const char *name_suffix = trace_open_path(&name_object, name_text, &unused);
    if (target) {
        const struct object_attributes target_object = {.name = target};
        const char *target_suffix = trace_open_path(&target_object, target_text, &unused);
        kprintf("  [kernel] %s caller=%08x status=%08x name=%s%s target=%s%s\n",
                operation, caller, status, name_text, name_suffix, target_text, target_suffix);
    } else {
        kprintf("  [kernel] %s caller=%08x status=%08x name=%s%s\n",
                operation, caller, status, name_text, name_suffix);
    }
    xbox_io_trace_record(operation, caller, 0, 0, status, 0);
}

static uint32_t __attribute__((noinline)) STDCALL create_link(
    const struct ansi_string *name, const struct ansi_string *target)
{
    uint32_t status = create_link_impl(name, target);
    trace_link("CreateSymbolicLink", (uintptr_t)__builtin_return_address(0),
               status, name, target);
    return status;
}

static uint32_t __attribute__((noinline)) STDCALL delete_link(const struct ansi_string *name)
{
    uint32_t status = delete_link_impl(name);
    trace_link("DeleteSymbolicLink", (uintptr_t)__builtin_return_address(0),
               status, name, NULL);
    return status;
}

static uint32_t STDCALL open_link(uint32_t *handle, const struct object_attributes *object)
{
    if (!handle || !object || !valid_name(object->name)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (object->root || !object->name->length ||
        drive_prefix(object->name) != object->name->length) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = STATUS_OBJECT_NAME_NOT_FOUND;
    if (drive_link) {
        status = STATUS_TOO_MANY_OPENED_FILES;
        for (unsigned i = 0; i < sizeof(link_handles) / sizeof(link_handles[0]); i++) {
            if (!link_handles[i]) {
                *handle = link_handles[i] =
                    LINK_HANDLE_BASE | ((uint32_t)++next_handle << 4 & 0xffffu) | i;
                status = 0;
                break;
            }
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

struct string_output {
    uint16_t length, capacity;
    char *buffer;
};

static uint32_t STDCALL query_link(uint32_t handle, struct string_output *target,
                                    uint32_t *length)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = STATUS_INVALID_HANDLE;
    if (handle && link_handles[handle & 7] == handle) {
        if (length) {
            *length = sizeof(disc_target) - 1;
        }
        if (!target || !target->buffer) {
            status = STATUS_INVALID_PARAMETER;
        } else if (target->capacity < sizeof(disc_target) - 1) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            target->length = sizeof(disc_target) - 1;
            for (unsigned i = 0; i < target->length; i++) {
                target->buffer[i] = disc_target[i];
            }
            if (target->capacity > target->length) {
                target->buffer[target->length] = 0;
            }
            status = 0;
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

uint32_t xbox_disc_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 67: return (uintptr_t)create_link;
    case 69: return (uintptr_t)delete_link;
    case 187: return (uintptr_t)close_file;
    case 190: return (uintptr_t)create_file;
    case 202: return (uintptr_t)open_file;
    case 203: return (uintptr_t)open_link;
    case 207: return (uintptr_t)query_directory;
    case 211: return (uintptr_t)query_information;
    case 215: return (uintptr_t)query_link;
    case 218: return (uintptr_t)query_volume;
    case 219: return (uintptr_t)read_file;
    case 226: return (uintptr_t)set_information;
    case 236: return (uintptr_t)write_file;
    default: return 0;
    }
}
