/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host-side FATX regression test. Link with firmware/src/fatx.c. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "fatx.h"

static int seek_sector(FILE *disk, uint32_t lba)
{
    return fseek(disk, (long)lba * FATX_SECTOR_SIZE, SEEK_SET);
}

static int read_sector(void *context, uint32_t lba, void *buffer)
{
    FILE *disk = context;
    if (seek_sector(disk, lba)) {
        return -1;
    }
    size_t bytes = fread(buffer, 1, FATX_SECTOR_SIZE, disk);
    if (ferror(disk)) {
        return -1;
    }
    memset((uint8_t *)buffer + bytes, 0, FATX_SECTOR_SIZE - bytes);
    return 0;
}

static int write_sector(void *context, uint32_t lba, const void *buffer)
{
    FILE *disk = context;
    return seek_sector(disk, lba) ||
           fwrite(buffer, 1, FATX_SECTOR_SIZE, disk) != FATX_SECTOR_SIZE ||
           fflush(disk);
}

static void test_directory(uint32_t sectors, unsigned entry_bytes)
{
    FILE *disk = tmpfile();
    assert(disk);
    uint8_t header[FATX_SECTOR_SIZE] = {'F', 'A', 'T', 'X', [8] = 8, [12] = 1};
    assert(!write_sector(disk, 0, header));

    struct fatx_volume volume;
    assert(fatx_mount(&volume, sectors, read_sector, disk) == FATX_OK);
    assert(volume.fat_entry_size == entry_bytes);
    uint32_t free_before, free_after;
    assert(fatx_count_free(&volume, &free_before) == FATX_OK);
    uint32_t tdata, save, opened;
    assert(fatx_open_directory(&volume, 0, "TDATA", 5, NULL, &opened) ==
           FATX_NOT_FOUND);
    assert(fatx_open_directory(&volume, 0, "TDATA/missing/child", 19,
                               write_sector, &opened) == FATX_NOT_FOUND);
    assert(fatx_open_directory(&volume, 0, "\\TDATA", 6, write_sector, &tdata) == 1);
    assert(fatx_open_directory(&volume, tdata, "49470012", 8, write_sector, &save) == 1);
    assert(save != tdata);
    struct fatx_save file;
    uint8_t expected[5003], actual[5003];
    for (unsigned i = 0; i < sizeof(expected); i++) {
        expected[i] = i ^ (i >> 8);
    }
    assert(fatx_open_save(&volume, save, "Save.Bin", 8, write_sector, &file) == 1);
    assert(fatx_write_save(&volume, &file, 0, expected, sizeof(expected), write_sector) == FATX_OK);
    expected[4095] = 0x12;
    expected[4096] = 0x34;
    assert(fatx_write_save(&volume, &file, 4095, expected + 4095, 2, write_sector) == FATX_OK);

    /* Remount without retaining any previous in-memory volume state. */
    memset(&volume, 0, sizeof(volume));
    assert(fatx_mount(&volume, sectors, read_sector, disk) == FATX_OK);
    assert(fatx_open_directory(&volume, 0, "tdata", 5, write_sector, &opened) == FATX_OK);
    assert(opened == tdata);
    assert(fatx_open_directory(&volume, 0, "tdata/49470012", 14, NULL, &opened) == FATX_OK);
    assert(opened == save);
    assert(fatx_count_free(&volume, &free_after) == FATX_OK);
    assert(free_after + 4 == free_before);
    assert(fatx_open_save(&volume, 0, "tdata/49470012/save.bin", sizeof("tdata/49470012/save.bin") - 1, NULL, &file) == FATX_OK);
    struct fatx_file contents;
    assert(fatx_load_save(&volume, &file, &contents) == FATX_OK);
    assert(contents.size == sizeof(expected));
    assert(fatx_read(&contents, 0, actual, sizeof(actual)) == FATX_OK);
    assert(!memcmp(expected, actual, sizeof(expected)));
    assert(!fclose(disk));
}

int main(void)
{
    test_directory(4096, 2);
    test_directory(600000, 4);
    puts("FATX directory and save persistence PASS (FATX16 and FATX32)");
}
