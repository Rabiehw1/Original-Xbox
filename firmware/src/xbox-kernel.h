/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox kernel services for loaded titles: sections, exceptions, IRQL,
 * DPCs, timers, interrupts, device I/O and GPU/video memory services.
 * Signatures and structure layouts come from XboxDev/nxdk's public
 * xboxkrnl headers; the XBE section header from xboxdevwiki's XBE page. */
#ifndef FW_XBOX_KERNEL_H
#define FW_XBOX_KERNEL_H

#include <stdbool.h>
#include <stdint.h>

#include "xbe.h"

struct isr_frame;

/* Called by the XBE loader around a title's run. */
void xbox_kernel_begin(uint16_t title_fs, uint32_t image_base,
                       uint32_t image_size, const struct xbe_source *file,
                       uint32_t section_table, uint32_t section_count,
                       const uint8_t *loaded);
void xbox_kernel_finish(void);

/* Address of an export from items 4 and 5, or 0 if not one of them. */
uint32_t xbox_kernel_export(uint32_t ordinal);

/* Hooks. xbox_ke_tick runs from the 1 ms timer interrupt. xbox_seh_fault
 * runs for CPU exceptions and returns true if it passed the fault to the
 * title's exception handlers (the frame was rewritten to do that). */
void xbox_ke_tick(void);
bool xbox_seh_fault(struct isr_frame *frame);

/* Section loading (xbox-sections.c), used by the loader too. */
#define XBE_SECTION_PRELOAD 0x02u
bool xbox_section_is_loaded_at_start(uint32_t flags);
void xbox_sections_begin(const struct xbe_source *source, uint32_t image_base,
                         uint32_t image_size, uint32_t section_table,
                         uint32_t section_count, const uint8_t *loaded);
void xbox_sections_finish(void);
void xbox_ke_begin(void);
void xbox_ke_finish(void);
void xbox_io_finish(void);
void xbox_gpu_finish(void);

/* Internal helpers shared between the kernel files. */
uint16_t xbox_title_fs(void);
bool xbox_in_title_image(uint32_t address);

/* Executable title sections, recorded by the XBE loader. */
void xbox_title_code_reset(void);
void xbox_title_code_add(uint32_t address, uint32_t size);
bool xbox_in_title_code(uint32_t start, uint32_t size);
/* Call title code fn(args[0..nargs-1]) with FS set to fs. Works for both
 * stdcall and cdecl callees. Returns EAX. (xbox-kernel.asm) */
uint32_t xbox_call_title(uint16_t fs, uint32_t fn, uint32_t nargs,
                         const uint32_t *args);
/* Signal a dispatcher object (event, timer) and wake its waiters. */
void xbox_ke_signal_object(void *object);
/* Wait on a non-event dispatcher object; timeout as in the WDK. */
uint32_t xbox_timeout_ms(const int64_t *timeout);
uint32_t xbox_ke_wait(void *object, const int64_t *timeout);

uint32_t xbox_seh_export(uint32_t ordinal);
uint32_t xbox_section_export(uint32_t ordinal);
uint32_t xbox_ke_export(uint32_t ordinal);
uint32_t xbox_io_export(uint32_t ordinal);
uint32_t xbox_gpu_export(uint32_t ordinal);
uint32_t xbox_system_export(uint32_t ordinal);
void xbox_system_begin(void);
void xbox_system_finish(void);
uint32_t xbox_system_pending_launch_page(void);
/* A quick reboot to an executable on the same disc: its disc path. */
bool xbox_system_take_disc_relaunch(char *path, unsigned room);
/* A quick reboot to the dashboard (LDT_LAUNCH_DASHBOARD), which Coppermine
 * doesn't have: true once per request, with its reason. */
bool xbox_system_take_dashboard_request(uint32_t *reason);
bool xbox_system_disc_rejected(void);
/* The dashboard page a reason asks for ("network settings"), or NULL. */
const char *xbox_system_dashboard_reason_name(uint32_t reason);
/* XeImageFileName for the executable about to start (a disc path). */
void xbox_system_set_image_name(const char *disc_path);
uint64_t xbox_system_time(void);

/* Nonzero while a title interrupt service routine runs. */
extern volatile uint32_t xbox_title_isr_depth;

#endif
