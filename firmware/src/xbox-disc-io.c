/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox NT file ABI from XboxDev/nxdk's xboxkrnl.h. */
#include "xbox-disc-io.h"
#include "xdvdfs.h"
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
static struct {
    uint32_t handle, position;
    struct xdvdfs_file file;
} files[16];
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

static uint32_t STDCALL open_file(uint32_t *handle, uint32_t access,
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
    if (object->root || (access & ~0x801200a9u) || (options & ~0x70u)) {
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
    enum xdvdfs_result result = xdvdfs_open(disc_blocks, name->buffer + skip,
                                           name->length - skip, &files[i].file);
    if (result != XDVDFS_OK) {
        uint32_t code = result == XDVDFS_NO_TITLE ? STATUS_OBJECT_NAME_NOT_FOUND :
                                                   STATUS_IO_DEVICE_ERROR;
        return finish_io(io, code, 0);
    }
    files[i].position = 0;
    files[i].handle = HANDLE_BASE | ((uint32_t)++next_handle << 4 & 0xffffu) | i;
    *handle = files[i].handle;
    return finish_io(io, 0, 1); /* FILE_OPENED */
}

static uint32_t STDCALL close_file(uint32_t handle)
{
    unsigned i = handle & 15;
    if (!handle || files[i].handle != handle) {
        return STATUS_INVALID_HANDLE;
    }
    files[i].handle = 0;
    return 0;
}

static uint32_t STDCALL read_file(uint32_t handle, uint32_t event, void *apc,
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

uint32_t xbox_disc_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 187: return (uintptr_t)close_file;
    case 202: return (uintptr_t)open_file;
    case 219: return (uintptr_t)read_file;
    default: return 0;
    }
}
