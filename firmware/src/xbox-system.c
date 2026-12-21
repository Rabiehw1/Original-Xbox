/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * System information, settings, time conversion, SHA-1, object handles,
 * APC dispatch, file writes and shutdown services for titles.
 *
 * Sources: signatures, ordinals and the MM_STATISTICS, TIME_FIELDS,
 * XBOX_HARDWARE_INFO and XC_* setting numbers from XboxDev/nxdk's
 * xboxkrnl.h; NTSTATUS-to-Win32 error pairs from Microsoft's public
 * documentation; SHA-1 from FIPS 180-4; the EEPROM factory layout (AV
 * region at 0x58) and SMC power-off command from xboxdevwiki. Original code.
 *
 * Where each data value comes from:
 *   LaunchDataPage (164)       NULL at cold boot; retained for a supported
 *                              same-disc quick reboot. A dashboard launch
 *                              (LDT_LAUNCH_DASHBOARD, nxdk xboxkrnl.h)
 *                              ends the title; the disc loader restarts it
 *                              with no launch data, as after a cold boot.
 *   XeImageFileName (326)      the running executable's device path, e.g.
 *                              \Device\CdRom0\default.xbe (xboxdevwiki
 *                              Kernel exports; nxdk's nxGetCurrentXbeNtPath
 *                              and its D: mapping read it the same way).
 *   HalDiskCachePartitionCount 3: the console's three cache partitions
 *     (40)                     (X:, Y:, Z:), per xboxdevwiki's HDD layout.
 *   XboxKrnlVersion (324)      1.0.5838.1, a version number from the
 *                              public retail range (xboxdevwiki kernel
 *                              list); titles only compare it.
 *   XboxHardwareInfo (322)     Internal USB hub flag for Coppermine's 1.0
 *                              controller topology (xboxdevwiki.net/USB);
 *                              GPU revision = low byte of the NV2A chip ID
 *                              register; MCP revision = PCI revision ID of
 *                              00:01.0. Both read from the hardware.
 *   ExQueryNonVolatileSetting  AV region: EEPROM factory section 0x58,
 *     (24)                     falling back to NTSC-M (0x00400100). Other
 *                              settings: fixed defaults (English, stereo,
 *                              no parental control, UTC, game region 1,
 *                              DVD region 1), because the user section's
 *                              offsets aren't confirmed yet and the game
 *                              region lives in the encrypted section.
 *                              Unknown indexes are logged and refused.
 *   MmQueryStatistics (181)    the page allocator's live counts.
 *
 * Exports 323 (XboxHDKey), 325 (XboxSignatureKey) and 354
 * (XboxAlternateSignatureKeys) are Microsoft secret keys. They are
 * zero-filled placeholders here and must stay that way: the real values
 * can't be used in a clean-room firmware. Titles that sign saves with them
 * still run, but their signatures won't match a real console's.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "ata.h"
#include "cpu.h"
#include "gpu.h"
#include "mm.h"
#include "pci.h"
#include "smbus.h"
#include "xbox-disc-io.h"
#include "xbox-hdd-io.h"
#include "xbox-calltrace.h"
#include "xbox-kernel.h"
#include "xbox-memory.h"
#include "xbox-thread.h"

#define STDCALL  __attribute__((stdcall))
#define FASTCALL __attribute__((fastcall))

#define STATUS_SUCCESS            0x00000000u
#define STATUS_NOT_IMPLEMENTED    0xC0000002u
#define STATUS_INVALID_HANDLE     0xC0000008u
#define STATUS_INVALID_PARAMETER  0xC000000Du
#define STATUS_ACCESS_DENIED      0xC0000022u
#define STATUS_OBJECT_TYPE_MISMATCH 0xC0000024u
#define STATUS_BUFFER_TOO_SMALL   0xC0000023u
#define STATUS_OBJECT_NAME_NOT_FOUND 0xC0000034u
#define STATUS_MEDIA_WRITE_PROTECTED 0xC00000A2u

#define XBOX_HW_FLAG_INTERNAL_USB_HUB (1u << 0)

/* ---- data exports --------------------------------------------------------- */

static uint32_t launch_data_page;                 /* NULL: cold boot */
static uint32_t pending_launch_page;
/* The next executable on the same disc, as a disc path ("default.xbe",
 * "driving.xbe", "dir\\game.xbe"), chosen by a quick reboot. */
static char pending_launch_path[256];
/* A quick reboot asked for the dashboard, which Coppermine doesn't have:
 * the reason (the first LaunchData word) for the disc loader's message. */
static bool dashboard_requested;
static bool disc_rejected;
static uint32_t dashboard_reason;
static char image_file_name_buffer[300];
static struct {
    uint16_t length, maximum_length;
    char *buffer;
} image_file_name = {0, sizeof(image_file_name_buffer), image_file_name_buffer};

static const char cdrom_device[] = "\\Device\\CdRom0";

void xbox_system_set_image_name(const char *disc_path)
{
    unsigned n = 0;
    for (unsigned i = 0; cdrom_device[i] && n < sizeof(image_file_name_buffer) - 1; i++) {
        image_file_name_buffer[n++] = cdrom_device[i];
    }
    if (n < sizeof(image_file_name_buffer) - 1) {
        image_file_name_buffer[n++] = '\\';
    }
    for (unsigned i = 0; disc_path[i] && n < sizeof(image_file_name_buffer) - 1; i++) {
        char ch = disc_path[i];
        image_file_name_buffer[n++] = ch == '/' ? '\\' : ch;
    }
    image_file_name_buffer[n] = 0;
    image_file_name.length = (uint16_t)n;
    image_file_name.maximum_length = sizeof(image_file_name_buffer);
    kprintf("  [kernel] XeImageFileName = %s\n", image_file_name_buffer);
}
static uint32_t disk_cache_partition_count = 3;
static uint8_t hd_key[16];                        /* placeholder, see top */
static uint8_t signature_key[16];                 /* placeholder, see top */
static uint8_t alternate_signature_keys[16][16];  /* placeholder, see top */
static struct { uint16_t major, minor, build, qfe; } kernel_version =
    { 1, 0, 5838, 1 };
static struct { uint32_t flags; uint8_t gpu, mcp, reserved[2]; } hardware_info;
/* Object types are compared by address only. */
static uint32_t event_object_type[8];

static void log_once(uint32_t *seen, unsigned n, const char *what, uint32_t v)
{
    for (unsigned i = 0; i < n; i++) {
        if (seen[i] == v + 1) {
            return;
        }
        if (!seen[i]) {
            seen[i] = v + 1;
            kprintf("  [kernel] %s 0x%x\n", what, v);
            return;
        }
    }
}

/* ---- errors ----------------------------------------------------------------- */

static uint32_t STDCALL rtl_nt_status_to_dos_error(uint32_t status)
{
    static const uint32_t map[][2] = {
        { 0x00000000u, 0 },    { 0x00000103u, 997 }, { 0x00000102u, 258 },
        { 0x80000005u, 234 },  { 0x80000006u, 18 },  { 0xC0000001u, 31 },
        { 0xC0000002u, 1 },    { 0xC0000008u, 6 },   { 0xC000000Du, 87 },
        { 0xC000000Fu, 2 },    { 0xC0000011u, 38 },  { 0xC0000017u, 8 },
        { 0xC0000022u, 5 },    { 0xC0000023u, 122 }, { 0xC0000033u, 123 },
        { 0xC0000034u, 2 },    { 0xC0000035u, 183 }, { 0xC000003Au, 3 },
        { 0xC0000043u, 32 },   { 0xC000009Au, 1450 },{ 0xC00000A2u, 19 },
        { 0xC00000BBu, 50 },   { 0xC0000101u, 145 }, { 0xC0000120u, 995 },
        { 0x80000011u, 170 },  { 0xC000007Fu, 112 }, { 0xC0000010u, 1 },
        { 0xC0000013u, 21 },   /* STATUS_NO_MEDIA_IN_DEVICE -> ERROR_NOT_READY */
        { 0xC00000BAu, 5 },    /* STATUS_FILE_IS_A_DIRECTORY -> ERROR_ACCESS_DENIED */
        { 0xC0000102u, 1392 }, /* STATUS_FILE_CORRUPT_ERROR -> ERROR_FILE_CORRUPT */
        { 0xC0000103u, 267 },  /* STATUS_NOT_A_DIRECTORY -> ERROR_DIRECTORY */
        { 0xC000011Fu, 4 },    /* STATUS_TOO_MANY_OPENED_FILES -> ERROR_TOO_MANY_OPEN_FILES */
        { 0xC000014Fu, 1005 }, /* STATUS_UNRECOGNIZED_VOLUME -> ERROR_UNRECOGNIZED_VOLUME */
        { 0xC0000185u, 1117 }, /* STATUS_IO_DEVICE_ERROR -> ERROR_IO_DEVICE */
    };
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (map[i][0] == status) {
            return map[i][1];
        }
    }
    if ((status & 0xFFFF0000u) == 0x80070000u) {
        return status & 0xFFFFu;          /* HRESULT_FROM_WIN32 */
    }
    return 317;   /* ERROR_MR_MID_NOT_FOUND, as for unmapped codes */
}

/* ---- time ------------------------------------------------------------------- */

struct time_fields {
    int16_t year, month, day, hour, minute, second, milliseconds, weekday;
};

static uint64_t div_u64(uint64_t n, uint32_t d, uint32_t *rem)
{
    uint32_t hi = (uint32_t)(n >> 32), lo = (uint32_t)n;
    uint32_t q_hi = hi / d, r = hi % d, q_lo;
    __asm__("divl %4" : "=a"(q_lo), "=d"(r) : "a"(lo), "d"(r), "rm"(d));
    if (rem) {
        *rem = r;
    }
    return ((uint64_t)q_hi << 32) | q_lo;
}

/* Days since 1601-01-01 (proleptic Gregorian, public-domain algorithm). */
static uint32_t days_from_civil(int32_t y, uint32_t m, uint32_t d)
{
    y -= m <= 2;
    int32_t era = y / 400;                       /* y >= 1600 */
    uint32_t yoe = (uint32_t)(y - era * 400);
    uint32_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (uint32_t)(era * 146097 + (int32_t)doe) - 584694u;  /* 1601-01-01 */
}

static void STDCALL rtl_time_to_time_fields(const int64_t *time,
                                            struct time_fields *f)
{
    uint32_t rem;
    uint64_t ms_total = div_u64((uint64_t)*time, 10000u, NULL);
    uint64_t seconds = div_u64(ms_total, 1000u, &rem);
    f->milliseconds = (int16_t)rem;
    uint32_t days = (uint32_t)div_u64(seconds, 86400u, &rem);
    f->hour = (int16_t)(rem / 3600);
    f->minute = (int16_t)(rem / 60 % 60);
    f->second = (int16_t)(rem % 60);
    f->weekday = (int16_t)((days + 1) % 7);      /* 1601-01-01 was a Monday */

    uint32_t z = days + 584694u;                 /* days since 0000-03-01 */
    uint32_t era = z / 146097, doe = z % 146097;
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1;
    uint32_t m = mp < 10 ? mp + 3 : mp - 9;
    f->year = (int16_t)(yoe + era * 400 + (m <= 2));
    f->month = (int16_t)m;
    f->day = (int16_t)d;
}

static uint8_t STDCALL rtl_time_fields_to_time(const struct time_fields *f,
                                               int64_t *time)
{
    static const uint8_t month_days[] = { 31, 29, 31, 30, 31, 30, 31, 31, 30,
                                          31, 30, 31 };
    if (f->year < 1601 || f->month < 1 || f->month > 12 || f->day < 1 ||
        f->day > month_days[f->month - 1] || f->hour < 0 || f->hour > 23 ||
        f->minute < 0 || f->minute > 59 || f->second < 0 || f->second > 59 ||
        f->milliseconds < 0 || f->milliseconds > 999) {
        return 0;
    }
    bool leap = (f->year % 4 == 0 && f->year % 100 != 0) || f->year % 400 == 0;
    if (f->month == 2 && f->day == 29 && !leap) {
        return 0;
    }
    uint32_t days = days_from_civil(f->year, (uint32_t)f->month,
                                    (uint32_t)f->day);
    uint64_t seconds = (uint64_t)days * 86400u + (uint32_t)f->hour * 3600u +
                       (uint32_t)f->minute * 60u + (uint32_t)f->second;
    *time = (int64_t)((seconds * 1000u + (uint32_t)f->milliseconds) * 10000u);
    return 1;
}

/* ---- SHA-1 (FIPS 180-4) ----------------------------------------------------- */

struct sha1 {
    uint32_t h[5];
    uint32_t count_low, count_high;   /* bytes */
    uint8_t block[64];
};

static uint32_t rol(uint32_t x, unsigned n)
{
    return (x << n) | (x >> (32 - n));
}

static void sha1_block(struct sha1 *s, const uint8_t *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
               (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | (~b & d), k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d, k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d, k = 0xCA62C1D6u;
        }
        uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d, d = c, c = rol(b, 30), b = a, a = t;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e;
}

static void STDCALL xc_sha_init(struct sha1 *s)
{
    s->h[0] = 0x67452301u, s->h[1] = 0xEFCDAB89u, s->h[2] = 0x98BADCFEu;
    s->h[3] = 0x10325476u, s->h[4] = 0xC3D2E1F0u;
    s->count_low = s->count_high = 0;
}

static void STDCALL xc_sha_update(struct sha1 *s, const uint8_t *data,
                                  uint32_t length)
{
    uint32_t used = s->count_low & 63;
    uint32_t before = s->count_low;
    s->count_low += length;
    s->count_high += s->count_low < before;
    while (length) {
        uint32_t n = 64 - used < length ? 64 - used : length;
        for (uint32_t i = 0; i < n; i++) {
            s->block[used + i] = data[i];
        }
        used += n, data += n, length -= n;
        if (used == 64) {
            sha1_block(s, s->block);
            used = 0;
        }
    }
}

static void STDCALL xc_sha_final(struct sha1 *s, uint8_t *digest)
{
    uint32_t hi = s->count_high << 3 | s->count_low >> 29;
    uint32_t lo = s->count_low << 3;
    static const uint8_t pad = 0x80, zero = 0;
    xc_sha_update(s, &pad, 1);
    while ((s->count_low & 63) != 56) {
        xc_sha_update(s, &zero, 1);
    }
    uint8_t length[8] = { (uint8_t)(hi >> 24), (uint8_t)(hi >> 16),
                          (uint8_t)(hi >> 8), (uint8_t)hi, (uint8_t)(lo >> 24),
                          (uint8_t)(lo >> 16), (uint8_t)(lo >> 8), (uint8_t)lo };
    xc_sha_update(s, length, 8);
    for (int i = 0; i < 20; i++) {
        digest[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
    }
}

_Static_assert(sizeof(struct sha1) == 92, "SHA context fits XAPI's buffer");

/* Public XcRC4 and XcHMAC signatures from nxdk. The RC4 state belongs to
 * the caller and is reused across successive in-place transforms. */
struct rc4_state {
    uint8_t i, j;
    uint8_t permutation[256];
};

_Static_assert(sizeof(struct rc4_state) == 258, "RC4 context size");

static void STDCALL xc_rc4_key(struct rc4_state *state, uint32_t bytes,
                               const uint8_t *key)
{
    if (!state || !bytes || !key) {
        return;
    }
    state->i = state->j = 0;
    for (unsigned i = 0; i < sizeof(state->permutation); i++) {
        state->permutation[i] = i;
    }
    uint8_t j = 0;
    for (unsigned i = 0; i < sizeof(state->permutation); i++) {
        uint8_t value = state->permutation[i];
        j += value + key[i % bytes];
        state->permutation[i] = state->permutation[j];
        state->permutation[j] = value;
    }
}

static void STDCALL xc_rc4_crypt(struct rc4_state *state, uint32_t bytes,
                                 uint8_t *buffer)
{
    if (!state || !buffer) {
        return;
    }
    for (uint32_t n = 0; n < bytes; n++) {
        uint8_t i = ++state->i;
        uint8_t value = state->permutation[i];
        state->j += value;
        uint8_t j = state->j;
        state->permutation[i] = state->permutation[j];
        state->permutation[j] = value;
        buffer[n] ^= state->permutation[(uint8_t)(state->permutation[i] + value)];
    }
}

static void STDCALL xc_hmac(const uint8_t *key, uint32_t key_bytes,
                            const uint8_t *first, uint32_t first_bytes,
                            const uint8_t *second, uint32_t second_bytes,
                            uint8_t *digest)
{
    if ((!key && key_bytes) || (!first && first_bytes) ||
        (!second && second_bytes) || !digest) {
        return;
    }
    struct sha1 hash;
    uint8_t pad[64] = {0};
    uint8_t inner[20];
    if (key_bytes > sizeof(pad)) {
        xc_sha_init(&hash);
        xc_sha_update(&hash, key, key_bytes);
        xc_sha_final(&hash, pad);
    } else {
        for (uint32_t i = 0; i < key_bytes; i++) {
            pad[i] = key[i];
        }
    }
    for (unsigned i = 0; i < sizeof(pad); i++) {
        pad[i] ^= 0x36;
    }
    xc_sha_init(&hash);
    xc_sha_update(&hash, pad, sizeof(pad));
    xc_sha_update(&hash, first, first_bytes);
    xc_sha_update(&hash, second, second_bytes);
    xc_sha_final(&hash, inner);
    for (unsigned i = 0; i < sizeof(pad); i++) {
        pad[i] ^= 0x36 ^ 0x5c;
    }
    xc_sha_init(&hash);
    xc_sha_update(&hash, pad, sizeof(pad));
    xc_sha_update(&hash, inner, sizeof(inner));
    xc_sha_final(&hash, digest);
}

/* ---- settings ----------------------------------------------------------------- */

#define REG_DWORD  4
#define REG_BINARY 3

static uint32_t eeprom_dword(uint8_t offset, uint32_t fallback)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b;
        if (smbus_read_byte(SMBUS_ADDR_EEPROM, (uint8_t)(offset + i), &b) != 0) {
            return fallback;
        }
        v |= (uint32_t)b << (8 * i);
    }
    return v ? v : fallback;
}

static uint32_t STDCALL ex_query_non_volatile_setting(uint32_t index,
                                                      uint32_t *type,
                                                      void *value,
                                                      uint32_t length,
                                                      uint32_t *result_length)
{
    static uint32_t seen[16];
    uint32_t dword;
    if (index == 0xFFFF || index == 0xFF) {
        /* XC_MAX_ALL: the whole 256-byte EEPROM, as binary (Cxbx-Reloaded,
         * a GPL emulator, documents the same behaviour). nxdk's xboxkrnl.h
         * defines XC_MAX_ALL as 0xFFFF, which its C runtime asks for to
         * seed rand_s; 0xFF is kept for callers that pass it. */
        if (type) {
            *type = REG_BINARY;
        }
        if (result_length) {
            *result_length = 256;
        }
        if (!value || length < 256) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        for (unsigned i = 0; i < 256; i++) {
            uint8_t b;
            if (smbus_read_byte(SMBUS_ADDR_EEPROM, (uint8_t)i, &b) != 0) {
                return 0xC0000185u;        /* STATUS_IO_DEVICE_ERROR */
            }
            ((uint8_t *)value)[i] = b;
        }
        return STATUS_SUCCESS;
    }
    switch (index) {
    case 0x07: dword = 1; break;          /* XC_LANGUAGE: English */
    case 0x08: dword = 0; break;          /* XC_VIDEO: no extra modes */
    case 0x09: dword = 0; break;          /* XC_AUDIO: stereo */
    case 0x0A: case 0x0C: dword = 0; break;   /* parental control off */
    case 0x0B: dword = 0; break;
    case 0x11: dword = 0; break;          /* XC_MISC */
    case 0x12: dword = 1; break;          /* XC_DVD_REGION */
    case 0x00: case 0x03: case 0x06: dword = 0; break;   /* UTC */
    case 0x103:                           /* XC_FACTORY_AV_REGION */
        dword = eeprom_dword(0x58, 0x00400100u);   /* NTSC-M, 60 Hz */
        break;
    case 0x104: dword = 1; break;         /* XC_FACTORY_GAME_REGION: NA */
    default:
        log_once(seen, 16, "non-volatile setting not supported:", index);
        if (result_length) {
            *result_length = 0;
        }
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (type) {
        *type = REG_DWORD;
    }
    if (result_length) {
        *result_length = 4;
    }
    if (!value || length < 4) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    *(uint32_t *)value = dword;
    return STATUS_SUCCESS;
}

/* ---- memory statistics ----------------------------------------------------------- */

struct mm_statistics {
    uint32_t length, total_pages, available_pages, committed, reserved;
    uint32_t cache, pool, stack, image;
};

static uint32_t STDCALL mm_query_statistics(struct mm_statistics *s)
{
    if (!s || s->length != sizeof(*s)) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t total = mm_ram_bytes() / MM_PAGE_SIZE;
    uint32_t free = mm_free_page_count();
    *s = (struct mm_statistics){
        .length = sizeof(*s), .total_pages = total, .available_pages = free,
        .committed = (total - free) * MM_PAGE_SIZE,
        .reserved = (total - free) * MM_PAGE_SIZE,
        .cache = ata_cache_pages(),
    };
    return STATUS_SUCCESS;
}

/* ---- objects and APCs ---------------------------------------------------------- */

static uint32_t STDCALL ob_reference_object_by_handle(uint32_t handle,
                                                      void *type,
                                                      void **object)
{
    static uint32_t seen[8];
    uint32_t status = xbox_thread_reference(handle, type, object);
    if (status == STATUS_INVALID_HANDLE) {
        log_once(seen, 8, "ObReferenceObjectByHandle not supported for handle", handle);
    }
    return status;
}

static void FASTCALL obf_dereference_object(void *object)
{
    xbox_thread_dereference(object);
}

static uint32_t STDCALL nt_queue_apc_thread(uint32_t thread, uint32_t routine,
                                            uint32_t a1, uint32_t a2,
                                            uint32_t a3)
{
    return xbox_thread_queue_apc(thread, routine, a1, a2, a3);
}

/* The kernel calls this as the APC for overlapped file I/O: ApcContext is
 * the title's completion routine (error, bytes, overlapped). */
struct io_status_block { uint32_t status, information; };

static void STDCALL nt_user_io_apc_dispatcher(uint32_t context,
                                              struct io_status_block *iosb,
                                              uint32_t reserved)
{
    (void)reserved;
    if (!context || !iosb) {
        return;
    }
    uint32_t args[3] = { rtl_nt_status_to_dos_error(iosb->status),
                         iosb->information, (uint32_t)iosb };
    uint16_t fs;
    __asm__ volatile ("mov %%fs, %0" : "=rm"(fs));
    xbox_call_title(fs, context, 3, args);
}

/* ---- files ------------------------------------------------------------------- */

static uint32_t STDCALL nt_write_file(uint32_t handle, uint32_t event,
                                      uint32_t apc, uint32_t apc_context,
                                      struct io_status_block *iosb,
                                      const void *buffer, uint32_t length,
                                      const int64_t *offset)
{
    static uint32_t seen[4];
    if (xbox_hdd_is_handle(handle)) {
        uint32_t status = xbox_hdd_write(handle, iosb, buffer, length, offset);
        if (event || apc) {
            xbox_io_completed(event, apc, apc_context, iosb);
        }
        return status;
    }
    uint32_t status = xbox_disc_is_handle(handle) ?
                      STATUS_MEDIA_WRITE_PROTECTED : STATUS_INVALID_HANDLE;
    log_once(seen, 4, "NtWriteFile refused (read-only or unknown handle), bytes",
             length);
    if (iosb) {
        iosb->status = status;
        iosb->information = 0;
    }
    return status;
}

static uint32_t STDCALL nt_flush_buffers_file(uint32_t handle,
                                              struct io_status_block *iosb)
{
    if (xbox_hdd_is_handle(handle)) {
        return xbox_hdd_flush(handle, iosb);
    }
    uint32_t status = xbox_disc_is_handle(handle) ? STATUS_SUCCESS :
                      STATUS_INVALID_HANDLE;
    if (iosb) {
        iosb->status = status;
        iosb->information = 0;
    }
    return status;
}

static uint32_t STDCALL io_dismount_volume_by_name(const void *name)
{
    (void)name;
    return STATUS_SUCCESS;   /* nothing is cached for writing */
}

/* ---- shutdown ------------------------------------------------------------------- */

/* nxdk HAL_SHUTDOWN_REGISTRATION. Higher priority is called first; equal
 * priorities in the order they were registered. Each entry is removed
 * before its routine runs, so a routine can't run twice. */
struct shutdown_registration {
    uint32_t routine;
    int32_t priority;
    struct { uint32_t flink, blink; } list;
};

#define MAX_SHUTDOWN 32
static struct shutdown_registration *shutdown_list[MAX_SHUTDOWN];
static uint32_t shutdown_count;
static volatile uint8_t shutdown_pending;

static uint8_t STDCALL hal_is_reset_or_shutdown_pending(void)
{
    return shutdown_pending;
}

static void STDCALL hal_register_shutdown_notification(
    struct shutdown_registration *r, uint8_t add)
{
    if (!r) {
        return;
    }
    uint32_t flags = cpu_irq_save();
    uint32_t i = 0;
    while (i < shutdown_count && shutdown_list[i] != r) {
        i++;
    }
    if (i < shutdown_count) {                  /* remove an existing entry */
        for (; i + 1 < shutdown_count; i++) {
            shutdown_list[i] = shutdown_list[i + 1];
        }
        shutdown_count--;
    }
    if (add && !shutdown_pending) {
        if (shutdown_count == MAX_SHUTDOWN) {
            kprintf("  [kernel] too many shutdown notifications\n");
        } else {
            uint32_t at = 0;
            while (at < shutdown_count &&
                   shutdown_list[at]->priority >= r->priority) {
                at++;
            }
            for (uint32_t j = shutdown_count; j > at; j--) {
                shutdown_list[j] = shutdown_list[j - 1];
            }
            shutdown_list[at] = r;
            shutdown_count++;
        }
    }
    cpu_irq_restore(flags);
}

/* Mark shutdown pending and run the title's notifications. */
static void run_shutdown_notifications(void)
{
    shutdown_pending = 1;
    for (;;) {
        uint32_t flags = cpu_irq_save();
        struct shutdown_registration *r = NULL;
        if (shutdown_count) {
            r = shutdown_list[0];
            for (uint32_t i = 1; i < shutdown_count; i++) {
                shutdown_list[i - 1] = shutdown_list[i];
            }
            shutdown_count--;
        }
        cpu_irq_restore(flags);
        if (!r) {
            break;
        }
        if (r->routine) {
            uint32_t args[1] = { (uint32_t)r };
            xbox_call_title(xbox_title_fs(), r->routine, 1, args);
        }
    }
}

static _Noreturn void smc_power(uint8_t value, const char *what)
{
    kprintf("[fw-status] ok: title asked for %s\n", what);
    smbus_write_byte(SMBUS_ADDR_SMC, 0x02, value);   /* SMC reset/power */
    for (;;) {
        cpu_cli();
        cpu_hlt();
    }
}

static void STDCALL hal_initiate_shutdown(void)
{
    run_shutdown_notifications();
    smc_power(0x80, "power off");
}

typedef void (STDCALL *terminate_fn)(uint32_t);

/* LaunchDataPage's public header layout and launch types from nxdk
 * xboxkrnl.h. */
struct launch_header {
    uint32_t type, title_id;
    char path[520];
    uint32_t flags;
};
enum {
    LDT_TITLE = 0,
    LDT_LAUNCH_DASHBOARD = 1,
    LDT_NONE = 0xFFFFFFFFu,
};

/* Logs the quick reboot and its launch page. Returns true for the observed
 * disc-security rejection; *reason gets the first LaunchData word (the
 * dashboard reason), or 0 if it can't be read. */
static bool trace_quick_reboot(uint32_t caller, uint32_t *reason)
{
    *reason = 0;
    xbox_trace_dump(512);
    kprintf("  [kernel] quick reboot caller=%08x in-title=%s\n",
            caller, xbox_in_title_image(caller) ? "yes" : "no");

    struct launch_header header;
    uint32_t flags = cpu_irq_save();
    uint32_t address = launch_data_page;
    bool readable = address && mm_ram_range_present(address, sizeof(header));
    if (readable) {
        header = *(const struct launch_header *)address;
    }
    cpu_irq_restore(flags);

    if (!address) {
        kprintf("  [kernel] quick reboot launch page: none\n");
        return false;
    }
    if (!readable) {
        kprintf("  [kernel] quick reboot launch page=%08x unreadable\n", address);
        return false;
    }

    char path[sizeof(header.path) + 1];
    unsigned length = 0;
    while (length < sizeof(header.path) && header.path[length]) {
        unsigned char ch = header.path[length];
        path[length++] = ch >= 32 && ch < 127 ? ch : '?';
    }
    path[length] = 0;
    kprintf("  [kernel] quick reboot launch page=%08x type=%08x title=%08x "
            "flags=%08x target=%s%s\n",
            address, header.type, header.title_id, header.flags,
            length ? path : "(empty)",
            length == sizeof(header.path) ? " (unterminated)" : "");

    /* LaunchData starts at page offset 0x400 (532-byte header + 492 pad,
     * nxdk LAUNCH_DATA_PAGE). Print its first four little-endian words;
     * for a dashboard launch the first is the reason. */
    enum { LAUNCH_DATA_OFFSET = 0x400 };
    uint32_t words[4];
    bool security_exit = false;
    flags = cpu_irq_save();
    readable = mm_ram_range_present(address + LAUNCH_DATA_OFFSET, sizeof(words));
    if (readable) {
        const uint8_t *p = (const uint8_t *)(address + LAUNCH_DATA_OFFSET);
        for (unsigned i = 0; i < 4; i++) {
            words[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 |
                       (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
        }
        /* Observed rejection: an immediate, untargeted dashboard return
         * with the default reason after retrying the security read. */
        security_exit = header.type == LDT_LAUNCH_DASHBOARD && !length &&
                        words[0] == 0 && xbox_disc_security_retried();
        *reason = words[0];
    }
    cpu_irq_restore(flags);
    if (readable) {
        if (security_exit) {
            kprintf("  [kernel] disc security check failed: this image needs its security data (.ss) or a media-patched executable\n");
        }
        kprintf("  [kernel] quick reboot launch data at %08x: "
                "%08x %08x %08x %08x\n", address + LAUNCH_DATA_OFFSET,
                words[0], words[1], words[2], words[3]);
    } else {
        kprintf("  [kernel] quick reboot launch data at %08x unreadable\n",
                address + LAUNCH_DATA_OFFSET);
    }
    return security_exit;
}

/* A launch path on this disc: "\\Device\\CdRom0[\\dir...];file.xbe", the
 * launch page's directory;file form (nxdk XLaunchXBE). Writes the disc
 * path ("dir\\file.xbe") to out. */
static unsigned prefix_length(const char *path, const char *prefix)
{
    unsigned i = 0;
    for (; prefix[i]; i++) {
        char a = path[i], b = prefix[i];
        if (a >= 'A' && a <= 'Z') {
            a += 'a' - 'A';
        }
        if (b >= 'A' && b <= 'Z') {
            b += 'a' - 'A';
        }
        if (a != b) {
            return 0;
        }
    }
    return i;
}

/* The disc as a device ("\\Device\\CdRom0") or as the D: drive a disc
 * title's D: maps to ("\\??\\D:", as nxdk's XLaunchXBE writes it). */
static bool disc_launch_path(const char *path, char *out, unsigned room)
{
    unsigned i = prefix_length(path, cdrom_device);
    if (!i) {
        i = prefix_length(path, "\\??\\D:");
    }
    if (!i) {
        return false;
    }
    if (path[i] != '\\' && path[i] != ';') {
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

uint32_t xbox_system_pending_launch_page(void)
{
    return pending_launch_page;
}

bool xbox_system_take_disc_relaunch(char *path, unsigned room)
{
    if (!pending_launch_page) {
        return false;
    }
    unsigned n = 0;
    while (pending_launch_path[n] && n + 1 < room) {
        path[n] = pending_launch_path[n];
        n++;
    }
    path[n] = 0;
    /* The old title allocated this single page amid its pools. After
     * teardown, pack it with kernel allocations so it doesn't divide
     * the next title's largest physical run. LaunchDataPage is indirect. */
    void *page = xbox_memory_allocate_contiguous(MM_PAGE_SIZE);
    if (page && mm_physical((uintptr_t)page) > mm_physical(pending_launch_page)) {
        __builtin_memcpy(page, (void *)(uintptr_t)pending_launch_page, MM_PAGE_SIZE);
        kprintf("  [kernel] packed launch page %08x at %08x for disc relaunch\n",
                pending_launch_page, (uintptr_t)page);
        xbox_memory_free_contiguous((void *)(uintptr_t)pending_launch_page);
        pending_launch_page = (uintptr_t)page;
    } else if (page) {
        xbox_memory_free_contiguous(page);
    }
    launch_data_page = pending_launch_page;
    pending_launch_page = 0;
    return true;
}

/* LDT_LAUNCH_DASHBOARD reasons, nxdk xboxkrnl.h: the dashboard page a
 * title asked for, for the log and the restart message. */
const char *xbox_system_dashboard_reason_name(uint32_t reason)
{
    switch (reason) {
    case 0:  return "main menu";
    case 1:  return "error";
    case 2:  return "saved games";
    case 3:  return "settings";
    case 4:  return "music";
    case 6:  return "network settings";
    case 7:  return "Xbox Live sign-up";
    case 8:  return "Xbox Live message";
    case 9:  return "Xbox Live policies";
    case 10: return "Xbox Live menu";
    case 11: return "account name change";
    case 12: return "billing details";
    default: return NULL;
    }
}

bool xbox_system_disc_rejected(void)
{
    return disc_rejected;
}

bool xbox_system_take_dashboard_request(uint32_t *reason)
{
    uint32_t flags = cpu_irq_save();
    bool requested = dashboard_requested;
    *reason = dashboard_reason;
    dashboard_requested = false;
    dashboard_reason = 0;
    cpu_irq_restore(flags);
    return requested;
}

/* Routines: 0 halt, 1 reboot, 2 quick reboot, 3 kernel-debugger reboot,
 * 4 fatal error (nxdk FIRMWARE_REENTRY). */
static void __attribute__((noinline)) STDCALL hal_return_to_firmware(uint32_t routine)
{
    static const char *const names[] = { "halt", "reboot", "quick reboot",
                                         "debugger reboot", "fatal error" };
    kprintf("  [kernel] title returned to firmware (%s)\n",
            routine < 5 ? names[routine] : "unknown");
    if (routine == 2) {
        uint32_t reason;
        bool security_exit = trace_quick_reboot((uintptr_t)__builtin_return_address(0),
                                                &reason);
        disc_rejected = security_exit;
        uint32_t address = launch_data_page;
        if (xbox_memory_is_launch_page(address)) {
            const struct launch_header *header = (const void *)(uintptr_t)address;
            char path[sizeof(header->path) + 1];
            __builtin_memcpy(path, header->path, sizeof(header->path));
            path[sizeof(header->path)] = 0;
            bool title_launch = header->type == LDT_TITLE || header->type == LDT_NONE;
            /* A title may select a disc executable without launch data. */
            if (title_launch &&
                disc_launch_path(path, pending_launch_path, sizeof(pending_launch_path))) {
                pending_launch_page = address;
                kprintf("  [kernel] launching %s from this disc\n", pending_launch_path);
            } else if (header->type == LDT_LAUNCH_DASHBOARD && !security_exit) {
                /* The title chose the dashboard executable itself (C:'s
                 * xboxdash.xbe, or a disc's dashupdate.xbe when C: has
                 * none). Coppermine has no dashboard and never runs a
                 * dashboard or updater, so the title ends here. */
                const char *name = xbox_system_dashboard_reason_name(reason);
                dashboard_requested = true;
                dashboard_reason = reason;
                if (name) {
                    kprintf("  [kernel] title asked for the Xbox dashboard (%s, reason %u); "
                            "Coppermine has none\n", name, reason);
                } else {
                    kprintf("  [kernel] title asked for the Xbox dashboard (reason %u); "
                            "Coppermine has none\n", reason);
                }
                if (path[0]) {
                    kprintf("  [kernel] not starting the dashboard the title chose: %s\n", path);
                }
            } else if (title_launch) {
                kprintf("  [kernel] launch target not on this disc: not supported\n");
            } else if (header->type != LDT_LAUNCH_DASHBOARD) {
                kprintf("  [kernel] launch type %u: not supported\n", header->type);
            }
        }
    }
    run_shutdown_notifications();
    /* A quick reboot ends every thread of the title, as on the console. */
    if (routine == 2 && (pending_launch_page || dashboard_requested)) {
        xbox_threads_request_reboot();
    }
    if (routine == 0) {
        smc_power(0x80, "power off");
    }
    if (routine == 1) {
        smc_power(0x01, "reboot");
    }
    /* Return through normal title teardown so only the pending launch page
     * survives a same-disc reboot. */
    ((terminate_fn)xbox_thread_export(258))(routine == 4 ? 0xC0000001u : 0);
}

void xbox_system_finish(void)
{
    uint32_t flags = cpu_irq_save();
    if (shutdown_count) {
        kprintf("  [kernel] %u shutdown notifications dropped at title exit\n",
                shutdown_count);
    }
    shutdown_count = 0;
    shutdown_pending = 0;
    launch_data_page = pending_launch_page;
    cpu_irq_restore(flags);
}

/* MCPX Ethernet MDIO registers mirror the controller in hw/xbox/mcpx/nvnet. */
enum {
    PHY_MDIO_ADDR = 0x190 / 4, PHY_MDIO_DATA = 0x194 / 4,
    PHY_BUSY = 0x8000, PHY_WRITE = 0x0400, PHY_ADDRESS = 1 << 5,
    PHY_BMCR = 0, PHY_BMSR = 1, PHY_ANAR = 4, PHY_ANLPAR = 5,
    PHY_AUTO = 0x1000, PHY_FULL_DUPLEX = 0x0100,
    PHY_LINK_UP = 0x0004,
};

static uint32_t phy_cached_link;

static volatile uint32_t *phy_controller(void)
{
    if (!MEMPROFILE_EMULATOR || pci_read32(0, 4, 0, 0) != 0x01c310deu) {
        return NULL;
    }
    uint32_t bar = pci_bar_address(0, 4, 0, 0);
    return bar && bar != 0xfffffff0u ? (volatile uint32_t *)(uintptr_t)bar : NULL;
}

static uint16_t phy_read(volatile uint32_t *nic, unsigned reg)
{
    nic[PHY_MDIO_ADDR] = PHY_BUSY | PHY_ADDRESS | reg;
    for (unsigned retry = 0; retry < 256; retry++) {
        if (!(nic[PHY_MDIO_ADDR] & PHY_BUSY)) {
            return nic[PHY_MDIO_DATA];
        }
    }
    return UINT16_MAX;
}

static uint32_t phy_poll_link(volatile uint32_t *nic)
{
    uint16_t status = phy_read(nic, PHY_BMSR);
    if (status == UINT16_MAX || !(status & PHY_LINK_UP)) {
        return 0;
    }
    uint16_t local = phy_read(nic, PHY_ANAR);
    uint16_t partner = phy_read(nic, PHY_ANLPAR);
    uint16_t common = local != UINT16_MAX && partner != UINT16_MAX ? local & partner : 0;
    if (common & 0x100) return 0x01 | 0x02 | 0x08; /* 100BASE-TX full duplex */
    if (common & 0x280) return 0x01 | 0x02 | 0x10; /* 100BASE-TX/T4 half duplex */
    if (common & 0x040) return 0x01 | 0x04 | 0x08; /* 10BASE-T full duplex */
    if (common & 0x020) return 0x01 | 0x04 | 0x10; /* 10BASE-T half duplex */
    return 0x01;
}

static uint32_t STDCALL phy_get_link_state(uint8_t update)
{
    if (update) {
        uint32_t flags = cpu_irq_save();
        volatile uint32_t *nic = phy_controller();
        phy_cached_link = nic ? phy_poll_link(nic) : 0;
        cpu_irq_restore(flags);
    }
    return phy_cached_link;
}

static uint32_t STDCALL phy_initialize(uint8_t force_reset, void *parameter)
{
    (void)parameter;
    uint32_t flags = cpu_irq_save();
    volatile uint32_t *nic = phy_controller();
    if (!nic || phy_read(nic, PHY_BMSR) == UINT16_MAX) {
        phy_cached_link = 0;
        cpu_irq_restore(flags);
        return STATUS_NOT_IMPLEMENTED;
    }
    if (force_reset) {
        /* The virtual PHY stores BMCR verbatim. Reapply its power-on mode
         * without resetting DMA or changing the host-controlled link. */
        nic[PHY_MDIO_DATA] = PHY_AUTO | PHY_FULL_DUPLEX;
        nic[PHY_MDIO_ADDR] = PHY_BUSY | PHY_WRITE | PHY_ADDRESS | PHY_BMCR;
    }
    phy_cached_link = phy_poll_link(nic);
    uint32_t link = phy_cached_link;
    cpu_irq_restore(flags);
    kprintf("  [kernel] Ethernet PHY initialized: link flags=%02x\n", link);
    return STATUS_SUCCESS;
}

/* ---- exports --------------------------------------------------------------------- */

void xbox_system_begin(void)
{
    /* The emulator attaches the four-port daughterboard in system/vl.c. */
    hardware_info.flags = MEMPROFILE_EMULATOR ? XBOX_HW_FLAG_INTERNAL_USB_HUB : 0;
    hardware_info.gpu = (uint8_t)g_gpu.boot0;
    hardware_info.mcp = (uint8_t)pci_read32(0, 1, 0, 0x08);
    kprintf("  [kernel] XboxHardwareInfo flags=%08x\n", hardware_info.flags);
    dashboard_requested = false;
    dashboard_reason = 0;
    disc_rejected = false;
}

uint32_t xbox_system_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 16:  return (uint32_t)event_object_type;
    case 24:  return (uint32_t)ex_query_non_volatile_setting;
    case 40:  return (uint32_t)&disk_cache_partition_count;
    case 47:  return (uint32_t)hal_register_shutdown_notification;
    case 49:  return (uint32_t)hal_return_to_firmware;
    case 91:  return (uint32_t)io_dismount_volume_by_name;
    case 164: return (uint32_t)&launch_data_page;
    case 326: return (uint32_t)&image_file_name;
    case 181: return (uint32_t)mm_query_statistics;
    case 198: return (uint32_t)nt_flush_buffers_file;
    case 206: return (uint32_t)nt_queue_apc_thread;
    case 232: return (uint32_t)nt_user_io_apc_dispatcher;
    case 236: return (uint32_t)nt_write_file;
    case 246: return (uint32_t)ob_reference_object_by_handle;
    case 250: return (uint32_t)obf_dereference_object;
    case 301: return (uint32_t)rtl_nt_status_to_dos_error;
    case 304: return (uint32_t)rtl_time_fields_to_time;
    case 305: return (uint32_t)rtl_time_to_time_fields;
    case 322: return (uint32_t)&hardware_info;
    case 323: return (uint32_t)hd_key;
    case 324: return (uint32_t)&kernel_version;
    case 325: return (uint32_t)signature_key;
    case 252: return (uint32_t)phy_get_link_state;
    case 253: return (uint32_t)phy_initialize;
    case 335: return (uint32_t)xc_sha_init;
    case 336: return (uint32_t)xc_sha_update;
    case 337: return (uint32_t)xc_sha_final;
    case 338: return (uint32_t)xc_rc4_key;
    case 339: return (uint32_t)xc_rc4_crypt;
    case 340: return (uint32_t)xc_hmac;
    case 354: return (uint32_t)alternate_signature_keys;
    case 358: return (uint32_t)hal_is_reset_or_shutdown_pending;
    case 360: return (uint32_t)hal_initiate_shutdown;
    default:  return 0;
    }
}
