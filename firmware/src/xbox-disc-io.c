/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox NT file ABI from XboxDev/nxdk's xboxkrnl.h. */
#include "xbox-disc-io.h"
#include "xbox-thread.h"
#include "xbox-sync.h"
#include "xdvdfs.h"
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
    uint32_t handle, position;
    bool directory;
    uint32_t entries_seen;
    unsigned pending;
    uint16_t nodes[64];
    struct xdvdfs_file file;
};
static struct disc_handle files[16];
static uint16_t next_handle;

void xbox_disc_set_media(uint32_t blocks)
{
    disc_blocks = blocks;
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

static uint32_t finish_io(struct io_status *io, uint32_t code, uint32_t bytes)
{
    if (io) {
        io->result = code;
        io->bytes = bytes;
    }
    return code;
}

static uint32_t open_file_locked(uint32_t *handle, uint32_t access,
                                  const struct object_attributes *object,
                                  struct io_status *io, uint32_t share,
                                  uint32_t options)
{
    (void)share;
    if (!handle || !io || !object || !object->name || !object->name->buffer ||
        object->name->length > object->name->capacity) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    /* Read attributes/data, read control, synchronize and generic read. */
    if (object->root || (access & ~0x801200a9u) || (options & ~0x71u)) {
        return finish_io(io, STATUS_NOT_SUPPORTED, 0);
    }
    if (!disc_blocks) {
        return finish_io(io, STATUS_NO_MEDIA_IN_DEVICE, 0);
    }
    const struct ansi_string *name = object->name;
    unsigned skip = prefix(name, "\\device\\cdrom0\\");
    if (!skip) {
        skip = prefix(name, "\\??\\d:\\");
    }
    if (!skip) {
        skip = prefix(name, "d:\\");
    }
    if (!skip) {
        return finish_io(io, STATUS_OBJECT_NAME_NOT_FOUND, 0);
    }

    unsigned i = 0;
    while (i < sizeof(files) / sizeof(files[0]) && files[i].handle) {
        i++;
    }
    if (i == sizeof(files) / sizeof(files[0])) {
        return finish_io(io, STATUS_TOO_MANY_OPENED_FILES, 0);
    }
    struct disc_handle *file = &files[i];
    enum xdvdfs_result result = xdvdfs_lookup(disc_blocks, name->buffer + skip,
                                             name->length - skip, &file->file,
                                             &file->directory);
    if (result != XDVDFS_OK) {
        uint32_t code = result == XDVDFS_NO_TITLE ? STATUS_OBJECT_NAME_NOT_FOUND :
                                                   STATUS_IO_DEVICE_ERROR;
        return finish_io(io, code, 0);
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
    files[i].position = 0;
    files[i].handle = HANDLE_BASE | ((uint32_t)++next_handle << 4 & 0xffffu) | i;
    *handle = files[i].handle;
    return finish_io(io, 0, 1); /* FILE_OPENED */
}

static uint32_t close_file_locked(uint32_t handle)
{
    uint32_t status;
    if (xbox_thread_close(handle, &status) || xbox_sync_close(handle, &status)) {
        return status;
    }
    unsigned i = handle & 15;
    if (!handle || files[i].handle != handle) {
        return STATUS_INVALID_HANDLE;
    }
    files[i].handle = 0;
    return 0;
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
        (offset && (*offset < -2 || *offset == -1 || *offset > UINT32_MAX))) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    if (files[i].directory) {
        return finish_io(io, STATUS_FILE_IS_A_DIRECTORY, 0);
    }
    uint32_t pos = offset && *offset != -2 ? (uint32_t)*offset : files[i].position;
    if (!size) {
        return finish_io(io, 0, 0);
    }
    if (pos >= files[i].file.size) {
        return finish_io(io, STATUS_END_OF_FILE, 0);
    }
    uint32_t left = files[i].file.size - pos;
    if (size > left) {
        size = left;
    }
    if (xdvdfs_read(&files[i].file, pos, out, size) != XBE_READ_OK) {
        return finish_io(io, STATUS_IO_DEVICE_ERROR, 0);
    }
    files[i].position = pos + size;
    return finish_io(io, 0, size);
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

static uint32_t STDCALL open_file(uint32_t *handle, uint32_t access,
    const struct object_attributes *object, struct io_status *io,
    uint32_t share, uint32_t options)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = open_file_locked(handle, access, object, io, share, options);
    kapi_mutex_unlock(&disc_handles_lock);
    return result;
}

static uint32_t STDCALL close_file(uint32_t handle)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = close_file_locked(handle);
    kapi_mutex_unlock(&disc_handles_lock);
    return result;
}

static uint32_t STDCALL read_file(uint32_t handle, uint32_t event, void *apc,
    void *context, struct io_status *io, void *out, uint32_t size,
    const int64_t *offset)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = read_file_locked(handle, event, apc, context, io, out, size, offset);
    kapi_mutex_unlock(&disc_handles_lock);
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

uint32_t xbox_disc_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 187: return (uintptr_t)close_file;
    case 202: return (uintptr_t)open_file;
    case 207: return (uintptr_t)query_directory;
    case 219: return (uintptr_t)read_file;
    default: return 0;
    }
}
