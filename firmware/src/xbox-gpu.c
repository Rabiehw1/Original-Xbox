/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * GPU and video memory services: GPU instance memory, page locking and
 * persistence, and the TV encoder option call. (Extended contiguous
 * allocation and page protection live in xbox-memory.c.)
 *
 * Sources: signatures from XboxDev/nxdk's xboxkrnl.h. Original code.
 *
 * Kernel RAM is identity-mapped and never paged out, so locking and
 * persisting pages need no work. The TV encoder options are not described
 * in any public header; each one a title asks for is logged and reports a
 * result of 0, so the log shows which ones to build next.
 */
#include <stdint.h>

#include "console.h"
#include "mm.h"
#include "video.h"
#include "xbox-kernel.h"

#define STDCALL __attribute__((stdcall))

/* Video mode the boot code chose; 0 is the default (not set by SMC). */
static uint32_t hal_boot_smc_video_mode;

static uint32_t logged_options[32];
static uint32_t logged_count;

static void STDCALL av_send_tv_encoder_option(uint32_t register_base,
                                              uint32_t option, uint32_t param,
                                              uint32_t *result)
{
    (void)register_base;
    bool seen = false;
    for (uint32_t i = 0; i < logged_count; i++) {
        seen |= logged_options[i] == option;
    }
    if (!seen) {
        if (logged_count < 32) {
            logged_options[logged_count++] = option;
        }
        kprintf("  [kernel] TV encoder option %u (param 0x%x) not supported\n",
                option, param);
    }
    if (result) {
        *result = 0;
    }
}

/* Instance memory is the GPU's own area at the top of RAM. The firmware
 * already keeps the top VIDEO_FRAMEBUFFER_RESERVE_MIB out of the page
 * allocator, and the title owns the display, so that area is handed over.
 * Returns the end of the area, as the kernel does. */
static uint32_t STDCALL mm_claim_gpu_instance_memory(uint32_t bytes,
                                                     uint32_t *padding)
{
    uint32_t reserve = VIDEO_FRAMEBUFFER_RESERVE_MIB << 20;
    if (padding) {
        *padding = 0;
    }
    if (bytes != UINT32_MAX && bytes > reserve) {
        kprintf("  [kernel] GPU instance memory of %u bytes is too large\n",
                bytes);
        return 0;
    }
    return mm_ram_bytes();
}

static void STDCALL mm_lock_unlock_buffer_pages(uint32_t base, uint32_t bytes,
                                                uint8_t unlock)
{
    (void)base; (void)bytes; (void)unlock;
}

static void STDCALL mm_lock_unlock_physical_page(uint32_t physical,
                                                 uint8_t unlock)
{
    (void)physical; (void)unlock;
}

static void STDCALL mm_persist_contiguous_memory(uint32_t base, uint32_t bytes,
                                                 uint8_t persist)
{
    (void)base; (void)bytes; (void)persist;
}

void xbox_gpu_finish(void)
{
    logged_count = 0;
}

uint32_t xbox_gpu_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 2:   return (uint32_t)av_send_tv_encoder_option;
    case 168: return (uint32_t)mm_claim_gpu_instance_memory;
    case 175: return (uint32_t)mm_lock_unlock_buffer_pages;
    case 176: return (uint32_t)mm_lock_unlock_physical_page;
    case 178: return (uint32_t)mm_persist_contiguous_memory;
    case 356: return (uint32_t)&hal_boot_smc_video_mode;
    default:  return 0;
    }
}
