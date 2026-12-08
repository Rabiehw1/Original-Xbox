/* SPDX-License-Identifier: GPL-2.0-or-later
 * Glue for the title kernel services in xbox-seh.c, xbox-sections.c,
 * xbox-ke.c, xbox-io.c and xbox-gpu.c. Original code. */
#include <stddef.h>
#include <stdint.h>

#include "sched.h"
#include "xbox-calltrace.h"
#include "xbox-disc-io.h"
#include "xbox-kernel.h"
#include "wait-probe.h"

static uint16_t title_fs;
static volatile bool title_running;
static volatile uint32_t title_generation;
static bool watchdog_started;

/* Every 20 s while a title runs, report what it has been calling. */
static void watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t generation = title_generation;
        for (unsigned second = 0; second < 20; second++) {
            sched_sleep(1000);
            if (title_running && wait_probe_has_news()) {
                wait_probe_report();
            }
        }
        if (title_running && generation == title_generation) {
            xbox_trace_activity();
            xbox_disc_report_reads();
        }
    }
}
static uint32_t title_base, title_end;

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
    title_generation++;
    title_running = true;
    if (!watchdog_started) {
        watchdog_started = sched_create(watchdog, NULL) == 0;
    }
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

uint16_t xbox_title_fs(void)
{
    return title_fs;
}

bool xbox_in_title_image(uint32_t address)
{
    return title_running && address >= title_base && address < title_end;
}

/* Executable sections of the running title. Diagnostics never print
 * bytes from these: the clean-room rules do not allow reading title
 * code. */
#define MAX_CODE_RANGES 32
static struct { uint32_t start, end; } code_ranges[MAX_CODE_RANGES];
static unsigned code_range_count;
static bool code_ranges_full;

void xbox_title_code_reset(void)
{
    code_range_count = 0;
    code_ranges_full = false;
}

void xbox_title_code_add(uint32_t address, uint32_t size)
{
    if (code_range_count == MAX_CODE_RANGES) {
        code_ranges_full = true;
        return;
    }
    code_ranges[code_range_count].start = address;
    code_ranges[code_range_count].end = address + size;
    code_range_count++;
}

bool xbox_in_title_code(uint32_t start, uint32_t size)
{
    if (code_ranges_full) {
        /* Not every range is known: treat the whole image as code. */
        return start < title_end && start + size > title_base;
    }
    for (unsigned i = 0; i < code_range_count; i++) {
        if (start < code_ranges[i].end && start + size > code_ranges[i].start) {
            return true;
        }
    }
    return false;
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
