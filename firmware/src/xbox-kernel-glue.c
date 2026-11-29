/* SPDX-License-Identifier: GPL-2.0-or-later
 * Glue for the title kernel services in xbox-seh.c, xbox-sections.c,
 * xbox-ke.c, xbox-io.c and xbox-gpu.c. Original code. */
#include <stdint.h>

#include "xbox-kernel.h"
#include "xbox-io-trace.h"

static uint16_t title_fs;
static uint32_t title_base, title_end;
static bool title_running;

void xbox_kernel_begin(uint16_t fs, uint32_t image_base, uint32_t image_size,
                       const struct xbe_source *file, uint32_t section_table,
                       uint32_t section_count, const uint8_t *loaded)
{
    title_fs = fs;
    title_base = image_base;
    title_end = image_base + image_size;
    xbox_sections_begin(file, image_base, image_size, section_table,
                        section_count, loaded);
    xbox_ke_begin();
    xbox_system_begin();
    xbox_io_trace_reset();
    title_running = true;
}

void xbox_kernel_finish(void)
{
    title_running = false;
    xbox_ke_finish();
    xbox_io_finish();
    xbox_gpu_finish();
    xbox_system_finish();
    xbox_sections_finish();
}

bool xbox_title_running(void)
{
    return title_running;
}

uint16_t xbox_title_fs(void)
{
    return title_fs;
}

bool xbox_in_title_image(uint32_t address)
{
    return title_running && address >= title_base && address < title_end;
}

uint32_t xbox_kernel_export(uint32_t ordinal)
{
    uint32_t (*const tables[])(uint32_t) = {
        xbox_seh_export, xbox_section_export, xbox_ke_export,
        xbox_io_export, xbox_gpu_export, xbox_system_export,
    };
    for (unsigned i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
        uint32_t address = tables[i](ordinal);
        if (address) {
            return address;
        }
    }
    return 0;
}
