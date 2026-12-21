/* SPDX-License-Identifier: GPL-2.0-or-later
 * cc -std=c11 -Wall -Wextra -Werror pages.c -o pages && ./pages
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "../../../hw/ide/mmc-pages.h"

int main(void)
{
    uint8_t buf[MMC_MODE_MAX + 1];
    memset(buf, 0xcc, sizeof(buf));
    unsigned n = mmc_mode_sense(buf, 0x3f, 0, 0, true);
    assert(n == MMC_MODE_MAX && buf[n] == 0xcc);
    assert(!buf[0] && buf[1] == n - 2 && !buf[6] && !buf[7]);
    assert(buf[8] == 1 && buf[16] == 0x0e && buf[32] == 0x2a);
    assert(buf[38] & 2);
    buf[1] = 0;
    assert(mmc_check_select(buf, n, true) == 0);
    assert(mmc_check_select(buf, n - 1, true) == 0x1a);
    assert(mmc_check_select(buf, n, false) == 0x26);
    assert(mmc_mode_sense(buf, 0x2a, 1, 0x70, false) == 30);
    assert(buf[2] == 0x70 && buf[9] == 20);
    for (unsigned i = 10; i < 30; i++) {
        assert(!buf[i]);
    }
    assert(!mmc_mode_sense(buf, 0x2b, 0, 0, false));
    struct mmc_geometry g = mmc_geometry(2295104);
    assert(!g.dual && g.end - g.first + 1 == 2295104 && !g.layer0_end);
    const uint32_t counts[] = {2295105, 3820880, 4173824};
    for (unsigned i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        g = mmc_geometry(counts[i]);
        uint32_t layer0 = g.layer0_end - g.first + 1;
        uint32_t layer1 = g.end - (0xffffff - g.layer0_end) + 1;
        assert(g.dual && !(layer0 % 16) && layer0 >= layer1);
        assert(layer0 + layer1 == counts[i]);
    }
    return 0;
}
