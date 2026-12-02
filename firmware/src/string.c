/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The compiler may emit calls to these even in freestanding code (struct
 * copies, large initialisers), so they must exist. Use fixed-size integer
 * copies in the bulk paths so unaligned buffers work without SIMD state.
 */
#include <stddef.h>
#include <stdint.h>

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;

    while (n >= 16) {
        __builtin_memcpy(d, s, sizeof(uint32_t));
        __builtin_memcpy(d + 4, s + 4, sizeof(uint32_t));
        __builtin_memcpy(d + 8, s + 8, sizeof(uint32_t));
        __builtin_memcpy(d + 12, s + 12, sizeof(uint32_t));
        d += 16;
        s += 16;
        n -= 16;
    }
    while (n >= sizeof(uint32_t)) {
        __builtin_memcpy(d, s, sizeof(uint32_t));
        d += sizeof(uint32_t);
        s += sizeof(uint32_t);
        n -= sizeof(uint32_t);
    }
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (d < s) {
        while (n--) {
            *d++ = *s++;
        }
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) {
            *--d = *--s;
        }
    }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = dst;

    uint32_t fill = (uint8_t)c * UINT32_C(0x01010101);
    while (n >= 16) {
        __builtin_memcpy(d, &fill, sizeof(fill));
        __builtin_memcpy(d + 4, &fill, sizeof(fill));
        __builtin_memcpy(d + 8, &fill, sizeof(fill));
        __builtin_memcpy(d + 12, &fill, sizeof(fill));
        d += 16;
        n -= 16;
    }
    while (n >= sizeof(fill)) {
        __builtin_memcpy(d, &fill, sizeof(fill));
        d += sizeof(fill);
        n -= sizeof(fill);
    }
    while (n--) {
        *d++ = (uint8_t)c;
    }
    return dst;
}
