/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox ABI from nxdk; SHA-1 algorithm from FIPS 180-4. */
#include <stdbool.h>
#include <stdint.h>

#define STDCALL __attribute__((stdcall))
#define DAY_MS 86400000u

struct time_fields {
    int16_t year, month, day, hour, minute, second, milliseconds, weekday;
};

static uint64_t div32(uint64_t value, uint32_t divisor, uint32_t *remainder)
{
    uint32_t high = value >> 32, low = value, rem = high % divisor, quot;
    __asm__("divl %4" : "=a"(quot), "=d"(*remainder)
                       : "a"(low), "d"(rem), "r"(divisor));
    return (uint64_t)(high / divisor) << 32 | quot;
}

static uint32_t days_before_year(uint32_t year)
{
    uint32_t prior = year - 1;
    /* The 388 leap days through 1600 precede the system time epoch. */
    return 365 * (year - 1601) + prior / 4 - prior / 100 + prior / 400 - 388;
}

static unsigned month_days(uint32_t year, unsigned month)
{
    static const uint8_t lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return lengths[month - 1] + (month == 2 && leap);
}

static uint8_t STDCALL fields_to_time(const struct time_fields *fields, int64_t *out)
{
    if (fields->year < 1601 || fields->month < 1 || fields->month > 12 ||
        fields->day < 1 || (unsigned)fields->day > month_days(fields->year, fields->month) ||
        fields->hour < 0 || fields->hour > 23 || fields->minute < 0 || fields->minute > 59 ||
        fields->second < 0 || fields->second > 59 ||
        fields->milliseconds < 0 || fields->milliseconds > 999) {
        return 0;
    }

    uint32_t days = days_before_year(fields->year) + fields->day - 1;
    for (unsigned month = 1; month < (unsigned)fields->month; month++) {
        days += month_days(fields->year, month);
    }
    uint32_t ms = ((fields->hour * 60u + fields->minute) * 60u + fields->second) *
                  1000u + fields->milliseconds;
    uint64_t total = (uint64_t)days * DAY_MS + ms;
    if (total > (uint64_t)INT64_MAX / 10000u) {
        return 0;
    }
    *out = total * 10000u;
    return 1;
}

static void STDCALL time_to_fields(const int64_t *time, struct time_fields *out)
{
    if (*time < 0) {
        *out = (struct time_fields){0};
        return;
    }
    uint32_t remainder, ms;
    uint64_t total = div32(*time, 10000, &remainder);
    uint32_t days = div32(total, DAY_MS, &ms);
    uint32_t year = 1601 + days / 146097 * 400;
    while (days_before_year(year + 1) <= days) {
        year++;
    }
    unsigned day = days - days_before_year(year), month = 1;
    while (day >= month_days(year, month)) {
        day -= month_days(year, month++);
    }
    *out = (struct time_fields){
        year, month, day + 1, ms / 3600000, (ms / 60000) % 60,
        (ms / 1000) % 60, ms % 1000, (days + 1) % 7,
    };
}

uint32_t __attribute__((stdcall)) xbox_status_to_dos(uint32_t status)
{
    if (!status) {
        return 0;
    }
    if ((status >> 16) == 0xc007) {
        return status & 0xffff;
    }
    switch (status) {
    case 0x00000102: return 1460; /* timeout */
    case 0x00000103: return 997;  /* pending */
    case 0x80000005: return 234;  /* more data */
    case 0x80000006: return 18;   /* no more files */
    case 0x80000011: return 170;  /* busy */
    case 0xc0000002: return 1;
    case 0xc0000003:
    case 0xc000000d: return 87;
    case 0xc0000004: return 24;
    case 0xc0000005: return 998;
    case 0xc0000008: return 6;
    case 0xc000000f:
    case 0xc0000034: return 2;
    case 0xc0000011: return 38;
    case 0xc0000013: return 1112;
    case 0xc0000017:
    case 0xc000009a: return 8;
    case 0xc0000022: return 5;
    case 0xc0000023: return 122;
    case 0xc0000033: return 123;
    case 0xc0000035: return 183;
    case 0xc000003a: return 3;
    case 0xc0000043: return 32;
    case 0xc000007f: return 112;
    case 0xc00000a2: return 19;
    case 0xc00000ba:
    case 0xc0000103: return 267;
    case 0xc00000bb: return 50;
    case 0xc000011f: return 4;
    case 0xc0000185: return 1117;
    default: return 317; /* ERROR_MR_MID_NOT_FOUND */
    }
}

struct sha1 {
    uint32_t h[5], lo, hi;
    uint8_t block[64];
};

_Static_assert(sizeof(struct sha1) <= 116, "Xbox SHA context size");

static uint32_t rol(uint32_t value, unsigned bits)
{
    return value << bits | value >> (32 - bits);
}

static void sha_block(struct sha1 *state)
{
    uint32_t w[16];
    for (unsigned i = 0; i < 16; i++) {
        const uint8_t *p = state->block + 4 * i;
        w[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
               (uint32_t)p[2] << 8 | p[3];
    }

    uint32_t a = state->h[0], b = state->h[1], c = state->h[2];
    uint32_t d = state->h[3], e = state->h[4];
    for (unsigned i = 0; i < 80; i++) {
        if (i >= 16) {
            w[i & 15] = rol(w[(i - 3) & 15] ^ w[(i - 8) & 15] ^
                            w[(i - 14) & 15] ^ w[i & 15], 1);
        }
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | (~b & d);
            k = 0x5a827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdc;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6;
        }
        uint32_t next = rol(a, 5) + f + e + k + w[i & 15];
        e = d;
        d = c;
        c = rol(b, 30);
        b = a;
        a = next;
    }
    state->h[0] += a;
    state->h[1] += b;
    state->h[2] += c;
    state->h[3] += d;
    state->h[4] += e;
}

static void STDCALL sha_init(struct sha1 *state)
{
    *state = (struct sha1){.h = {0x67452301,0xefcdab89,0x98badcfe,
                               0x10325476,0xc3d2e1f0}};
}

static void STDCALL sha_update(struct sha1 *state, const uint8_t *input, uint32_t bytes)
{
    unsigned slot = state->lo & 63;
    uint32_t old = state->lo;
    state->lo += bytes;
    state->hi += state->lo < old;
    for (uint32_t i = 0; i < bytes; i++) {
        state->block[slot++] = input[i];
        if (slot == 64) {
            sha_block(state);
            slot = 0;
        }
    }
}

static void STDCALL sha_final(struct sha1 *state, uint8_t *digest)
{
    uint32_t hi = state->hi << 3 | state->lo >> 29, lo = state->lo << 3;
    uint8_t pad[64] = {0x80};
    unsigned count = state->lo & 63;
    sha_update(state, pad, (count < 56 ? 56 : 120) - count);
    uint8_t length[8];
    for (unsigned i = 0; i < 4; i++) {
        length[i] = hi >> (24 - 8 * i);
        length[i + 4] = lo >> (24 - 8 * i);
    }
    sha_update(state, length, sizeof(length));
    for (unsigned i = 0; i < 20; i++) {
        digest[i] = state->h[i / 4] >> (24 - 8 * (i & 3));
    }
}

uint32_t xbox_runtime_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 301: return (uintptr_t)xbox_status_to_dos;
    case 304: return (uintptr_t)fields_to_time;
    case 305: return (uintptr_t)time_to_fields;
    case 335: return (uintptr_t)sha_init;
    case 336: return (uintptr_t)sha_update;
    case 337: return (uintptr_t)sha_final;
    default: return 0;
    }
}
