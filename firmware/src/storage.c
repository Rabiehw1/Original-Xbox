/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stock Xbox system partition boundaries from xboxdevwiki.net/Hard_Drive. */
#include "ata.h"
#include "console.h"
#include "fatx.h"
#include "kapi.h"
#include "sched.h"
#include "storage.h"
#include "xbe.h"
#include "xbox-disc-io.h"
#include "xdvdfs.h"

#define XBOX_C_START    (0x8CA80000u / ATA_SECTOR_SIZE)
#define XBOX_C_SECTORS  (0x1F400000u / ATA_SECTOR_SIZE)

static int read_c_sector(void *context, uint32_t lba, void *buffer)
{
    (void)context;
    return ata_read_sectors(XBOX_C_START + lba, 1, buffer) == ATA_OK ? 0 : -1;
}

static bool verify_fixture(const struct fatx_volume *volume)
{
    static const char expected[] = "Coppermine FATX fixture v1\n";
    struct fatx_file file;
    char proof[sizeof(expected)];

    if (fatx_open(volume, "/homebrew/proof.txt", &file) != FATX_OK ||
        file.size != sizeof(proof) - 1 ||
        fatx_read(&file, 0, proof, sizeof(proof) - 1) != FATX_OK) {
        return false;
    }
    for (unsigned i = 0; i < sizeof(proof) - 1; i++) {
        if (proof[i] != expected[i]) {
            return false;
        }
    }
    proof[sizeof(proof) - 1] = '\0';
    kprintf("  FATX PASS: %s", proof);
    return true;
}

/* A second task reads the disk while the XBE loads, to check that
 * concurrent callers queue for the ATA channel instead of failing. */
static const struct fatx_volume *shared_volume;
static struct kapi_semaphore reader_done;
static volatile bool reader_ok;

static void concurrent_reader(void *arg)
{
    (void)arg;
    bool ok = true;
    for (int i = 0; i < 8 && ok; i++) {
        struct fatx_file file;
        char buf[16];
        ok = fatx_open(shared_volume, "/homebrew/proof.txt", &file) ==
                 FATX_OK &&
             fatx_read(&file, 0, buf, sizeof(buf)) == FATX_OK &&
             buf[0] == 'C';
    }
    reader_ok = ok;
    kapi_semaphore_release(&reader_done, 1);
}

static enum xbe_read_result read_fatx(const void *file, uint32_t offset,
                                    void *buffer, uint32_t size)
{
    int result = fatx_read(file, offset, buffer, size);
    if (result == FATX_OK) {
        return XBE_READ_OK;
    }
    return result == FATX_CORRUPT ? XBE_READ_CORRUPT : XBE_READ_IO;
}

static void launch_title(const struct xbe_source *source, const char *media)
{
    uint32_t exit_code;
    enum xbe_result result = xbe_launch(source, &exit_code);
    if (result != XBE_OK) {
        kprintf("  %s FAIL: XBE: %s\n", media, xbe_result_string(result));
    } else if (exit_code != 0) {
        kprintf("  %s FAIL: homebrew XBE returned %u\n", media, exit_code);
    } else {
        kprintf("  %s PASS: homebrew XBE returned 0\n", media);
    }
}

static bool boot_disc(void)
{
    uint32_t blocks;
    enum ata_result ata = atapi_capacity(&blocks);
    if (ata != ATA_OK) {
        if (ata != ATA_ABSENT) {
            kprintf("  Disc: ATAPI probe failed (%s)\n", ata_result_string(ata));
        }
        return false;
    }
    kprintf("  ATAPI DVD: %u blocks (read-only PIO)\n", blocks);
    struct xdvdfs_file file;
    enum xdvdfs_result status = xdvdfs_open_default(blocks, &file);
    if (status != XDVDFS_OK) {
        const char *reason = status == XDVDFS_IO ? "disc read error" :
                             status == XDVDFS_FORMAT ? "invalid XDVDFS image" :
                             "no root default.xbe";
        kprintf("  Disc: %s\n", reason);
        return false;
    }
    kprintf("  XDVDFS PASS: opened /default.xbe (%u bytes)\n", file.size);
    /* Disc titles use the hard disk for saves and caches, so find it too.
     * A title without one still runs; its hard disk opens then fail. */
    enum ata_result hdd = ata_init();
    if (hdd == ATA_OK) {
        kprintf("  ATA primary HDD: %u sectors (read/write PIO)\n",
                ata_sector_count());
    } else {
        kprintf("  ATA primary HDD: %s\n", ata_result_string(hdd));
    }
    const struct xbe_source source = {file.size, &file, xdvdfs_read};
    xbox_disc_set_media(blocks);
    launch_title(&source, "Disc");
    xbox_disc_set_media(0);
    return true;
}

static void storage_demo(void *arg)
{
    (void)arg;
    if (boot_disc()) {
        return;
    }
    enum ata_result ata = ata_init();
    if (ata != ATA_OK) {
        kprintf("  Storage FAIL: ATA: %s\n", ata_result_string(ata));
        return;
    }
    uint32_t sectors = ata_sector_count();
    kprintf("  ATA primary HDD: %u sectors (read-only PIO)\n", sectors);
    if (sectors < XBOX_C_START + XBOX_C_SECTORS) {
        kprintf("  Storage FAIL: disk does not contain the Xbox system partition\n");
        return;
    }

    struct fatx_volume volume;
    int status = fatx_mount(&volume, XBOX_C_SECTORS, read_c_sector, 0);
    if (status != FATX_OK) {
        kprintf("  Storage FAIL: FATX mount (%d)\n", status);
        return;
    }
    if (!verify_fixture(&volume)) {
        kprintf("  Storage FAIL: unexpected FATX proof file\n");
        return;
    }

    struct fatx_file file;
    status = fatx_open(&volume, "/homebrew/default.xbe", &file);
    if (status != FATX_OK) {
        kprintf("  Storage FAIL: could not open homebrew XBE (%d)\n", status);
        return;
    }

    /* From here on this function always waits for the reader before
     * returning, because it uses `volume` on this stack. */
    shared_volume = &volume;
    kapi_semaphore_init(&reader_done, 0, 1);
    bool reader_started = sched_create(concurrent_reader, 0) == 0;
    const struct xbe_source source = {file.size, &file, read_fatx};
    launch_title(&source, "Storage");

    if (!reader_started || !kapi_semaphore_wait(&reader_done, 5000) ||
        !reader_ok) {
        kprintf("  Storage FAIL: concurrent reads from a second task\n");
    } else {
        kprintf("  Storage PASS: a second task read the disk concurrently\n");
    }
}

bool storage_start(void)
{
    if (xbe_reserve() != 0) {
        kprintf("  Storage FAIL: could not reserve the XBE load area\n");
        return false;
    }
    return sched_create(storage_demo, 0) == 0;
}
