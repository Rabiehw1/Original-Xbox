/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>

#define IMPORT __declspec(dllimport)
#define NTAPI __stdcall

struct name {
    uint16_t length, capacity;
    const char *text;
};

struct object {
    uint32_t root;
    const struct name *name;
    uint32_t flags;
};

struct status_block {
    uint32_t status, information;
};

struct volume_size {
    uint64_t total, available;
    uint32_t sectors, bytes;
};

IMPORT int DbgPrint(const char *, ...);
IMPORT uint32_t NTAPI NtOpenFile(uint32_t *, uint32_t, const struct object *,
                                struct status_block *, uint32_t, uint32_t);
IMPORT uint32_t NTAPI NtQueryVolumeInformationFile(uint32_t, struct status_block *,
                                                   void *, uint32_t, uint32_t);
IMPORT uint32_t NTAPI NtCreateFile(uint32_t *, uint32_t, const struct object *,
                                  struct status_block *, const int64_t *, uint32_t,
                                  uint32_t, uint32_t, uint32_t);
IMPORT uint32_t NTAPI NtWriteFile(uint32_t, uint32_t, void *, void *,
                                   struct status_block *, const void *, uint32_t,
                                   const int64_t *);
IMPORT uint32_t NTAPI NtReadFile(uint32_t, uint32_t, void *, void *,
                                  struct status_block *, void *, uint32_t,
                                  const int64_t *);
IMPORT uint32_t NTAPI NtClose(uint32_t);

#define NAME(text) {sizeof(text) - 1, sizeof(text), text}

int nxdk_fatx(void)
{
    static const struct name partition = NAME("\\Device\\Harddisk0\\partition1\\");
    static const struct name tdata = NAME("\\Device\\Harddisk0\\partition1\\TDATA");
    static const struct name title = NAME("49470012");
    static const struct name save = NAME("save.bin");
    static uint8_t bytes[20003];
    struct status_block io;
    struct volume_size size;
    struct object path = {0, &partition, 0x40};
    uint32_t disk, directory, child;
    uint32_t status = NtOpenFile(&disk, 0x00100001, &path, &io, 3, 0x00800021);
    if (status) {
        goto fail;
    }
    status = NtQueryVolumeInformationFile(disk, &io, &size, sizeof(size), 3);
    if (status || io.information != sizeof(size) || !size.available) {
        goto fail;
    }
    status = NtClose(disk);
    if (status) {
        goto fail;
    }

    path.name = &tdata;
    status = NtCreateFile(&directory, 0x00100001, &path, &io, 0, 0x80, 3, 3, 0x4021);
    if (status || (io.information != 1 && io.information != 2)) {
        goto fail;
    }
    uint32_t parent_action = io.information;
    path.root = directory;
    path.name = &title;
    status = NtCreateFile(&child, 0x00100001, &path, &io, 0, 0x80, 3, 3, 0x4021);
    if (status || io.information != parent_action) {
        goto fail;
    }
    path.root = child;
    path.name = &save;
    uint32_t file;
    status = NtCreateFile(&file, 0x00100003, &path, &io, 0, 0x80, 3, 3, 0x4060);
    if (status || io.information != parent_action) {
        goto fail;
    }
    const int64_t offset = 0;
    if (parent_action == 2) {
        for (unsigned i = 0; i < sizeof(bytes); i++) {
            bytes[i] = i ^ (i >> 8);
        }
        status = NtWriteFile(file, 0, 0, 0, &io, bytes, sizeof(bytes), &offset);
        if (status || io.information != sizeof(bytes)) {
            goto fail;
        }
    }
    for (unsigned i = 0; i < sizeof(bytes); i++) {
        bytes[i] = 0;
    }
    status = NtReadFile(file, 0, 0, 0, &io, bytes, sizeof(bytes), &offset);
    if (status || io.information != sizeof(bytes)) {
        goto fail;
    }
    for (unsigned i = 0; i < sizeof(bytes); i++) {
        if (bytes[i] != (uint8_t)(i ^ (i >> 8))) {
            goto fail;
        }
    }
    status = NtClose(file);
    if (status) {
        goto fail;
    }
    if ((status = NtClose(child)) || (status = NtClose(directory))) {
        goto fail;
    }
    DbgPrint("FATX BOOT %s PASS\n", parent_action == 2 ? "CREATE" : "PERSIST");
    return 0;

fail:
    DbgPrint("FATX BOOT FAIL status=%08x\n", status);
    return 1;
}
