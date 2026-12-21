/* SPDX-License-Identifier: GPL-2.0-or-later */
/* See host-options.h. Original code. */
#include "host-options.h"
#include "io.h"

#define HOST_OPTIONS_PORT 0xea
#define HOST_OPTIONS_PRESENT_MASK 0xc0
#define HOST_OPTIONS_PRESENT 0x40
#define HOST_OPTION_FAST_DISC 0x01
#define HOST_OPTION_VIRTUAL_VOLUME 0x02
#define HOST_OPTION_XGD1 0x04
#define HOST_REPORT_DASHBOARD 0x80

static uint8_t read_options(void)
{
    if (!MEMPROFILE_EMULATOR) {
        return 0xff;
    }
    return inb(HOST_OPTIONS_PORT);
}

static bool present(uint8_t value)
{
    return (value & HOST_OPTIONS_PRESENT_MASK) == HOST_OPTIONS_PRESENT;
}

bool host_options_present(void)
{
    return present(read_options());
}

bool host_options_fast_disc(void)
{
    uint8_t value = read_options();
    return present(value) && (value & HOST_OPTION_FAST_DISC);
}

bool host_options_virtual_volume(void)
{
    uint8_t value = read_options();
    return present(value) && (value & HOST_OPTION_VIRTUAL_VOLUME);
}

bool host_options_xgd1(void)
{
    uint8_t value = read_options();
    return present(value) && (value & HOST_OPTION_XGD1);
}

bool host_options_report_dashboard(uint32_t reason, uint8_t detail)
{
    if (!host_options_present()) {
        return false;
    }
    /* Optional diagnostic byte before the request. Older hosts ignore it. */
    outb(HOST_OPTIONS_PORT, detail & 0x7f);
    outb(HOST_OPTIONS_PORT, (uint8_t)(HOST_REPORT_DASHBOARD |
                                      (reason < 0x7f ? reason : 0x7f)));
    return true;
}
