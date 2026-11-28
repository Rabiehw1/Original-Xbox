/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * NV2A GPU detection.
 *
 * Sources:
 *   - PCI vendor/device ID 10de:02a0 from the public PCI ID database.
 *   - BAR0 = register block, BAR1 = framebuffer aperture, and the chip ID
 *     register at offset 0 of the master-control block: from the emulated
 *     hardware in hw/xbox/nv2a/ (nv2a.c, pmc.c, nv2a_regs.h), which
 *     describes the hardware, not Microsoft software.
 *
 * Nothing is drawn yet. Programming the display controller and the video
 * encoder is a later milestone.
 */
#include <stdint.h>

#include "console.h"
#include "gpu.h"
#include "pci.h"

#define NV2A_VENDOR 0x10DE
#define NV2A_DEVICE 0x02A0

#define NV_PMC_BOOT_0 0x000000

struct gpu_info g_gpu;

static inline uint32_t mmio_read32(uint32_t addr)
{
    return *(volatile uint32_t *)addr;
}

int gpu_init(void)
{
    if (pci_find(NV2A_VENDOR, NV2A_DEVICE, &g_gpu.bus, &g_gpu.dev,
                 &g_gpu.fn) != 0) {
        kprintf("  NV2A not found\n");
        return -1;
    }

    g_gpu.mmio = pci_bar_address(g_gpu.bus, g_gpu.dev, g_gpu.fn, 0);
    g_gpu.vram = pci_bar_address(g_gpu.bus, g_gpu.dev, g_gpu.fn, 1);

    if (g_gpu.mmio == 0) {
        kprintf("  register block was not assigned an address\n");
        return -1;
    }

    g_gpu.boot0 = mmio_read32(g_gpu.mmio + NV_PMC_BOOT_0);
    if (g_gpu.boot0 == 0xFFFFFFFF || g_gpu.boot0 == 0) {
        kprintf("  registers at %08x not responding (read %08x)\n",
                g_gpu.mmio, g_gpu.boot0);
        return -1;
    }

    g_gpu.present = 1;
    kprintf("  NV2A at %02x:%02x.%u, registers %08x, framebuffer %08x\n",
            g_gpu.bus, g_gpu.dev, g_gpu.fn, g_gpu.mmio, g_gpu.vram);
    kprintf("  chip ID register = %08x\n", g_gpu.boot0);
    return 0;
}
