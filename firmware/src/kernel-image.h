/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_KERNEL_IMAGE_H
#define FW_KERNEL_IMAGE_H

#include <stdbool.h>
#include <stdint.h>

/* Fixed guest kernel image base documented at xboxdevwiki.net/Kernel. */
#define KERNEL_IMAGE_BASE 0x80010000u

struct kernel_image_layout {
    uint32_t exports_rva, data_rva, data_physical, size;
};
extern struct kernel_image_layout kernel_image;

/* Called before paging. Header, code and exports go into reserved low RAM.
 * The caller maps the data section onto the live firmware data and BSS. */
bool kernel_image_build(void *physical_base, uint32_t capacity);

#endif
