/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_GPU_H
#define FW_GPU_H

#include <stdint.h>

struct gpu_info {
    int present;
    uint8_t bus, dev, fn;
    uint32_t mmio;          /* register block (BAR0) */
    uint32_t vram;          /* framebuffer aperture (BAR1) */
    uint32_t boot0;         /* chip ID register */
};

extern struct gpu_info g_gpu;

/* Find the GPU after PCI enumeration and check that its registers respond.
 * Returns 0 on success. */
int gpu_init(void);

#endif
