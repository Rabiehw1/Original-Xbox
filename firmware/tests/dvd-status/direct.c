/* SPDX-License-Identifier: GPL-2.0-or-later
 * Exercise the real firmware IOCTL path with mocked guest memory and ATAPI.
 * From firmware/ on Linux with i386 execution or qemu-i386:
 * clang -m32 -Os -ffreestanding -fno-pie -no-pie -nostdlib -ffunction-sections \
 *   -Wl,--gc-sections -Isrc tests/dvd-status/direct.c -o /tmp/dvd-status
 * qemu-i386 /tmp/dvd-status   (zero means pass, otherwise the failing line)
 */
#define FW_CPU_H
#define cpu_irq_save() 0u
#define cpu_irq_restore(f) ((void)(f))
#include "xbox-io.c"

static uint8_t header[64], page[4096];
static uint8_t reply[28] __attribute__((aligned(4)));
static struct io_status_block *completion;
static unsigned copies, compared;
static const char *immediate, *final;

void *memset(void *dst, int value, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        ((uint8_t *)dst)[i] = value;
    }
    return dst;
}
static bool full, optical, fail, timeout;
static unsigned calls;
static bool missing;

void *memcpy(void *dst, const void *src, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        ((uint8_t *)dst)[i] = ((const uint8_t *)src)[i];
    }
    return dst;
}

static bool equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

void kprintf(const char *fmt, ...)
{
    if (equal(fmt, "  [kernel] SCSI copy: seq=%u bytes=%u immediate=%s final=%s\n")) {
        __builtin_va_list args;
        __builtin_va_start(args, fmt);
        (void)__builtin_va_arg(args, unsigned);
        compared = __builtin_va_arg(args, unsigned);
        immediate = __builtin_va_arg(args, const char *);
        final = __builtin_va_arg(args, const char *);
        __builtin_va_end(args);
        copies++;
    }
}
bool mm_ram_range_writable(uint32_t a, uint32_t n)
{
    return (a == (uint32_t)header && n <= sizeof(header)) ||
           (a == (uint32_t)header + 44 && n <= 18) ||
           (a == (uint32_t)reply && n <= sizeof(reply));
}
bool mm_ram_range_present(uint32_t a, uint32_t n) { return mm_ram_range_writable(a, n); }
void *mm_alloc_pages(uint32_t n) { return n == 1 ? page : NULL; }
int mm_free_pages(void *p, uint32_t n) { return 0; }
bool xbox_disc_is_handle(uint32_t h) { return h == 1; }
bool disc_volume_is_virtual(void) { return !optical; }
bool host_options_present(void) { return true; }
bool host_options_xgd1(void) { return full; }
bool xbox_hdd_device_control(uint32_t h, uint32_t c, void *o, uint32_t n,
                             uint32_t *s, uint32_t *i) { return false; }
void xbox_disc_note_packet(const uint8_t p[12]) {}
void xbox_disc_note_dvd_status(bool c, bool t, bool m) { missing = m; }

enum ata_result atapi_pass_through(const uint8_t p[12], void *data, unsigned bytes,
                              unsigned *actual, bool *check, uint8_t sense[3])
{
    calls++;
    if (p[0] == 0x55) {
        if (bytes != 8 || p[8] != 8 || ((uint8_t *)data)[2] != 0x42) {
            return ATA_IO_ERROR;
        }
        *actual = 8;
        return ATA_OK;
    }
    if (p[0] == 0x5a && p[2] == 0x2a) {
        if (bytes != ((unsigned)p[7] << 8 | p[8])) {
            return ATA_IO_ERROR;
        }
        if (bytes) {
            ((uint8_t *)data)[bytes - 1] = 0xab;
        }
        *actual = bytes;
        return ATA_OK;
    }
    if (bytes != 28 || p[0] != 0x5a || p[2] != 0x3e || p[8] != 28 || timeout) {
        return ATA_IO_ERROR;
    }
    if (fail) {
        *check = true;
        sense[0] = 5;
        sense[1] = 0x24;
        return ATA_IO_ERROR;
    }
    *actual = 28;
    page[8] = 0x3e;
    page[10] = 1;
    return ATA_OK;
}

static uint32_t query(unsigned room)
{
    uint32_t dest = (uint32_t)reply;
    header[0] = 44;
    header[7] = 18;
    header[8] = 1;
    header[12] = 28;
    header[24] = 44;
    __builtin_memcpy(header + 20, &dest, 4);
    /* Armed and Dangerous omits CdbLength. */
    header[28] = 0x5a;
    header[30] = 0x3e;
    header[36] = 28;
    return nt_device_io_control_file(1, 0, 0, 0, NULL, IOCTL_SCSI_PASS_THROUGH_DIRECT,
                                      (uint32_t)header, room, 0, 0);
}

#define CHECK(e) do { if (!(e)) return __LINE__; } while (0)
static uint32_t standard(uint8_t op, unsigned allocation, unsigned room)
{
    header[7] = 18;
    header[8] = op == 0x55 ? 0 : 1;
    header[12] = room;
    header[28] = op;
    header[29] = op == 0x55 ? 0x10 : 0;
    header[30] = op == 0x55 ? 0 : 0x2a;
    header[35] = allocation >> 8;
    header[36] = allocation;
    return nt_device_io_control_file(1, 0, 0, 0, completion, IOCTL_SCSI_PASS_THROUGH_DIRECT,
                                      (uint32_t)header, sizeof(header), 0, 0);
}

static int test(void)
{
#if DISK_NO_MEDIA
    CHECK(query(64) == STATUS_NO_MEDIA_IN_DEVICE && calls == 0);
    CHECK(header[2] == 2 && header[12] == 0);
    full = true;
    CHECK(query(64) == STATUS_NO_MEDIA_IN_DEVICE && calls == 0);
    CHECK(header[2] == 2 && header[12] == 0 && !header[13] && !header[14] && !header[15]);
    CHECK(query(43) == STATUS_INVALID_PARAMETER);
    optical = true;
#else
    /* A converted image is present even without full-disc metadata.
     * Check both the drive's answer and the copy delivered to the title. */
    CHECK(query(64) == 0 && calls == 1 && missing);
    CHECK(!header[2] && header[12] == 28 && reply[10] && !reply[11] && !reply[12]);
    CHECK(copies == 1 && compared == 28 && equal(immediate, "match") && equal(final, "match"));
    calls = copies = 0;
    missing = false;
    full = true;
#endif
    CHECK(query(64) == 0 && calls == 1 && missing);
    CHECK(!header[2] && header[12] == 28 && reply[10] && !reply[11] && !reply[12]);
    CHECK(copies == 1 && compared == 28 && equal(immediate, "match") && equal(final, "match"));
    optical = true;
    missing = false;
    CHECK(query(64) == 0 && calls == 2 && missing);
    CHECK(!header[2] && header[12] == 28 && reply[10] && !reply[11] && !reply[12]);
#if !DISK_NO_MEDIA
    optical = false;
#endif
    fail = true;
    CHECK(query(44) == 0 && header[2] == 2 && !header[12] && !header[7]);
    CHECK(query(64) == 0 && header[7] == 18 && header[46] == 5 && header[56] == 0x24);
    timeout = true;
    CHECK(query(64) == STATUS_IO_DEVICE_ERROR && !header[12]);
    CHECK(copies == 2);
    full = fail = timeout = false;
    optical = true;
    header[6] = 10;
    CHECK(query(64) == 0 && header[12] == 28);
    CHECK(query(43) == STATUS_INVALID_PARAMETER);
    reply[7] = 0x77;
    CHECK(standard(0x5a, 7, 28) == 0 && header[12] == 7 && !header[2]);
    CHECK(reply[6] == 0xab && reply[7] == 0x77);
    CHECK(standard(0x5a, 512, 8) == 0 && header[12] == 8 && reply[7] == 0xab);
    CHECK(compared == 8 && equal(final, "match"));
    /* Overwrite the last byte during IOSB completion, after the first check. */
    completion = (struct io_status_block *)(reply + 20);
    CHECK(standard(0x5a, 28, 28) == 0 && reply[27] == 0);
    CHECK(compared == 28 && equal(immediate, "match") && equal(final, "mismatch"));
    completion = NULL;
    unsigned before = copies;
    CHECK(standard(0x5a, 0, 28) == 0 && !header[12] && !header[2]);
    reply[2] = 0x42;
    CHECK(standard(0x55, 8, 28) == 0 && header[12] == 8 && !header[2]);
    CHECK(standard(0x55, 9, 8) == STATUS_INVALID_PARAMETER && !header[12]);
    reply[8] = 0x30;
    CHECK(standard(0x55, 10, 10) == 0 && header[2] == 2 && !header[12]);
    CHECK(header[46] == 5 && header[56] == 0x26);
    CHECK(copies == before);
    return 0;
}

void _start(void)
{
    int rc = test();
    __asm__ volatile("int $0x80" :: "a"(1), "b"(rc));
}
