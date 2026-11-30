/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_MEMORY_H
#define FW_XBOX_MEMORY_H
#include <stdbool.h>
#include <stdint.h>

void *xbox_memory_allocate_contiguous(uint32_t bytes);
bool xbox_memory_has_framebuffer(uint32_t base, uint32_t bytes);
void xbox_memory_free_contiguous(void *base);
bool xbox_memory_is_launch_page(uint32_t address);
uint32_t xbox_memory_scanout_allocation(uint32_t physical);
void xbox_memory_finish(uint32_t retained_page, uint32_t scanout_base);
uint32_t xbox_memory_export(uint32_t ordinal);
/* True if the title committed this RAM page (wait probe). */
bool xbox_memory_title_frame(uint32_t frame);

#endif
