/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Original-Xbox firmware: first-stage boot stub.
 *
 * This is milestone 1 of the clean-room BIOS. It proves that our own code
 * can take over from reset with no MCPX boot ROM, talk to hardware and use
 * RAM. It does not load a kernel yet.
 */
#include <stdint.h>

#include "console.h"
#include "pci.h"

#define FW_NAME    "Original-Xbox firmware"
#define FW_VERSION "0.1.0"

/* Find how much RAM responds, in MiB, by writing a distinct marker at the
 * start of each MiB and reading them all back. The first 1 MiB holds our
 * data and stack, so testing starts at 1 MiB. */
static uint32_t probe_ram_mib(uint32_t max_mib)
{
    volatile uint32_t *p;
    uint32_t mib;

    for (mib = 1; mib < max_mib; mib++) {
        p = (volatile uint32_t *)(mib << 20);
        *p = 0x5A000000u | mib;
    }
    for (mib = 1; mib < max_mib; mib++) {
        p = (volatile uint32_t *)(mib << 20);
        if (*p != (0x5A000000u | mib)) {
            break;
        }
    }
    return mib;
}

void fw_main(void)
{
    console_init();

    kprintf("\n%s %s\n", FW_NAME, FW_VERSION);
    kprintf("Hello from clean-room code: reset vector -> protected mode -> C\n\n");

    kprintf("RAM: %u MiB responding\n\n", probe_ram_mib(128));

    kprintf("PCI devices:\n");
    int n = pci_scan(1);
    kprintf("%d device function(s) found\n\n", n);

    kprintf("Boot stub finished. Halting.\n");
}
