/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef IDE_MMC_PAGES_H
#define IDE_MMC_PAGES_H

/* Read-only standard optical pages. No vendor pages in the aggregate. */
#define MMC_MODE_MAX (8 + 8 + 16 + 22)

static inline unsigned mmc_page(uint8_t *p, unsigned code, bool locked,
                                unsigned pc)
{
    unsigned n;
    switch (code) {
    case 0x01: /* Read error recovery */
        n = 8;
        break;
    case 0x0e: /* Audio control */
        n = 16;
        break;
    case 0x2a: /* Capabilities and mechanical status */
        n = 22;
        break;
    default:
        return 0;
    }
    memset(p, 0, n);
    p[0] = code;
    p[1] = n - 2;
    if (pc == 1) {
        return n; /* No changeable fields. */
    }
    if (code == 1) {
        p[3] = 5;
    } else if (code == 0x2a) {
        p[2] = 0x3b;
        p[4] = 0x71;
        p[5] = 3 << 5;
        p[6] = 0x29 | ((locked && pc == 0) ? 2 : 0);
        p[8] = p[14] = 0x02; /* 704 KB/s */
        p[9] = p[15] = 0xc0;
        p[11] = 2; /* Volume levels */
        p[12] = 2; /* 512 KiB buffer */
    }
    return n;
}

static inline unsigned mmc_mode_sense(uint8_t *buf, unsigned code,
                                      unsigned pc, uint8_t medium, bool locked)
{
    static const uint8_t pages[] = { 0x01, 0x0e, 0x2a };
    unsigned size = 8;

    memset(buf, 0, 8); /* No block descriptors, independent of DBD. */
    buf[2] = medium;
    for (unsigned i = 0; i < sizeof(pages); i++) {
        if (code == 0x3f || code == pages[i]) {
            size += mmc_page(buf + size, pages[i], locked, pc);
        }
    }
    buf[1] = size - 2; /* Full length before allocation truncation. */
    return size == 8 ? 0 : size;
}

/* Accept unchanged standard pages. Return the ASC for invalid lists. */
static inline unsigned mmc_check_select(const uint8_t *buf, unsigned n,
                                        bool locked)
{
    uint8_t expected[22];
    uint64_t seen = 0;
    if (!n) {
        return 0;
    }
    if (n < 8) {
        return 0x1a; /* Parameter list length error */
    }
    if (buf[0] || buf[1] || buf[4] || buf[5] || buf[6] || buf[7]) {
        return 0x26; /* Invalid field in parameter list */
    }
    for (unsigned i = 8; i < n; ) {
        if (n - i < 2 || buf[i + 1] > n - i - 2) {
            return 0x1a;
        }
        unsigned size = mmc_page(expected, buf[i], locked, 0);
        if (!size || size != buf[i + 1] + 2u ||
            memcmp(buf + i, expected, size)) {
            return 0x26;
        }
        uint64_t bit = (uint64_t)1 << buf[i];
        if (seen & bit) {
            return 0x26;
        }
        seen |= bit;
        i += size;
    }
    return 0;
}

struct mmc_geometry {
    uint32_t first, end, layer0_end;
    bool dual;
};

/* Use only for a nonempty image in the 24-bit DVD address range. */
static inline struct mmc_geometry mmc_geometry(uint32_t blocks)
{
    struct mmc_geometry g = { .first = 0x30000 };
    g.dual = blocks > 2295104 && blocks <= 4173824;
    if (g.dual) {
        uint32_t layer0 = ((blocks + 31) / 32) * 16;
        g.layer0_end = g.first + layer0 - 1;
        /* OTP starts layer 1 at the 24-bit complement of the layer 0 end. */
        g.end = (0xffffff - g.layer0_end) + (blocks - layer0) - 1;
    } else {
        g.end = g.first + blocks - 1;
    }
    return g;
}
#endif
