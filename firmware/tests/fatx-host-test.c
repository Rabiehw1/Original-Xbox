/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Host test for fatx.c's write support, on an in-memory disk with the
 * stock E: layout. Build and run from firmware/:
 *   cc -Wall -fsanitize=address,undefined -Isrc tests/fatx-host-test.c \
 *      src/fatx.c -o /tmp/fatx-test && (cd /tmp && ./fatx-test) &&
 *   python3 tests/fatx-check.py /tmp/disk.img
 * fatx-check.py walks the resulting image independently of fatx.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "fatx.h"
#define SECTORS (0x1312D6000ull / 512)
static uint8_t *disk;
static int rd(void *c, uint32_t l, void *b) { (void)c; memcpy(b, disk + (uint64_t)l * 512, 512); return 0; }
static int wr(void *c, uint32_t l, const void *b) { (void)c; memcpy(disk + (uint64_t)l * 512, b, 512); return 0; }
static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); fails++; } } while (0)
int main(void)
{
    /* Same blank layout as test-fatx-boot.py, sized to the stock E:. */
    uint64_t bytes = SECTORS * 512, cluster = 32 * 512;
    uint64_t fat = ((bytes / cluster + 1) * 4 + 4095) & ~4095ull;
    disk = calloc(1, 4096 + fat + 64 * cluster);   /* only the start is used */
    memcpy(disk, "FATX", 4); disk[8] = 32; disk[12] = 1;
    memset(disk + 4096, 0xFF, 8);
    memset(disk + 4096 + fat, 0xFF, cluster);

    struct fatx_volume v;
    CHECK(fatx_mount_rw(&v, SECTORS, rd, wr, 0) == FATX_OK);
    uint32_t free0; CHECK(fatx_free_clusters(&v, &free0) == FATX_OK);
    struct fatx_entry root, tdata, title, file, again;
    CHECK(fatx_lookup(&v, "", 0, &root) == FATX_OK);
    CHECK(fatx_lookup(&v, "\\TDATA", 6, &tdata) == FATX_NOT_FOUND);
    CHECK(fatx_create(&v, &root, "TDATA", 5, 1, 0x12345678, &tdata) == FATX_OK);
    CHECK(fatx_create(&v, &root, "tdata", 5, 1, 0, &again) == FATX_EXISTS);
    CHECK(fatx_create(&v, &tdata, "49470012", 8, 1, 0, &title) == FATX_OK);
    CHECK(fatx_lookup(&v, "TDATA/49470012", 14, &again) == FATX_OK &&
          (again.attributes & FATX_ATTR_DIRECTORY) && again.cluster == title.cluster);
    CHECK(fatx_create(&v, &title, "save.dat", 8, 0, 0, &file) == FATX_OK);
    /* 40 KB pattern spans three 16 KB clusters; write at an offset to get
     * a zero-filled gap. */
    static uint8_t data[40000], back[41000];
    for (unsigned i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 7 + 3);
    CHECK(fatx_write(&v, &file, 1000, data, sizeof data, 0) == FATX_OK);
    CHECK(file.size == 41000);
    CHECK(fatx_lookup(&v, "\\TDATA\\49470012\\SAVE.DAT", 24, &again) == FATX_OK &&
          again.size == 41000 && again.cluster == file.cluster);
    CHECK(fatx_read_entry(&v, &again, 0, back, 41000) == FATX_OK);
    int zero = 1; for (int i = 0; i < 1000; i++) zero &= back[i] == 0;
    CHECK(zero && memcmp(back + 1000, data, sizeof data) == 0);
    uint32_t free1; fatx_free_clusters(&v, &free1);
    CHECK(free0 - free1 == 2 + 3);   /* two directories, three data clusters */
    CHECK(fatx_set_size(&v, &file, 10, 0) == FATX_OK);
    fatx_free_clusters(&v, &free1);
    CHECK(free0 - free1 == 3);
    CHECK(fatx_read_entry(&v, &file, 0, back, 10) == FATX_OK && back[0] == 0);
    /* Fill a directory past one cluster (256 slots) to make it grow. */
    char name[16];
    for (int i = 0; i < 300; i++) {
        int n = sprintf(name, "f%03d", i);
        struct fatx_entry e;
        if (fatx_create(&v, &title, name, n, 0, 0, &e) != FATX_OK) { CHECK(0); break; }
    }
    CHECK(fatx_lookup(&v, "TDATA/49470012/f299", 19, &again) == FATX_OK);
    uint32_t index = 0, len, count = 0; struct fatx_entry e; char nm[42];
    while (fatx_next_entry(&v, &title, &index, nm, &len, &e) == FATX_OK) count++;
    CHECK(count == 301);
    CHECK(fatx_delete(&v, &title) == FATX_NOT_EMPTY);
    CHECK(fatx_delete(&v, &file) == FATX_OK);
    CHECK(fatx_lookup(&v, "TDATA/49470012/save.dat", 23, &again) == FATX_NOT_FOUND);
    /* Read-only mount refuses writes. */
    struct fatx_volume ro;
    CHECK(fatx_mount(&ro, SECTORS, rd, 0) == FATX_OK);
    fatx_lookup(&ro, "", 0, &root);
    CHECK(fatx_create(&ro, &root, "x", 1, 0, 0, &e) == FATX_READ_ONLY);
    FILE *f = fopen("disk.img", "wb"); fwrite(disk, 1, 4096 + fat + 64 * cluster, f); fclose(f);
    printf(fails ? "FATX HOST TEST FAIL (%d)\n" : "FATX HOST TEST PASS\n", fails);
    return fails != 0;
}
