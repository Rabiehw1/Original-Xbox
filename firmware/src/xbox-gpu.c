/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * GPU and video memory services: GPU instance memory, page locking and
 * persistence, and the TV encoder option call. (Extended contiguous
 * allocation and page protection live in xbox-memory.c.)
 *
 * Sources: signatures from XboxDev/nxdk's xboxkrnl.h. Original code.
 *
 * Only private virtual reservation pages can move. Once locked, the frame
 * remains stable until decommit, even across nested lock/unlock pairs.
 * Unknown TV encoder options are logged and return 0.
 */
#include <stdbool.h>
#include <stdint.h>

#include "console.h"
#include "mm.h"
#include "smbus.h"
#include "xbox-exports.h"
#include "video.h"
#include "xbox-kernel.h"

#define STDCALL __attribute__((stdcall))

/* Video mode the boot code chose; 0 is the default (not set by SMC). */
static uint32_t hal_boot_smc_video_mode;

static uint32_t logged_options[32];
static uint32_t logged_count;
static bool logged_field_query;

/* AvSendTVEncoderOption option numbers and AV_* capability bits, as
 * documented by Cxbx-Reloaded (GPL) in src/core/kernel/common/xbox.h. */
#define AV_QUERY_AV_CAPABILITIES 6
#define AV_PACK_MASK      0x000000FFu
#define AV_STANDARD_MASK  0x00000F00u
#define AV_REFRESH_MASK   0x00C00000u
#define AV_DEFAULT_REGION 0x00400100u    /* NTSC-M, 60 Hz */

typedef uint32_t (STDCALL *query_setting_fn)(uint32_t, uint32_t *, void *,
                                             uint32_t, uint32_t *);

/* SMC video mode (the AV cable the system controller reports) to AV_PACK. */
static uint32_t av_pack(uint32_t smc_mode)
{
    switch (smc_mode) {
    case 0: return 3;   /* SCART */
    case 1: return 4;   /* HDTV */
    case 2: return 5;   /* VGA */
    case 3: return 2;   /* RF */
    case 4: return 6;   /* S-Video */
    case 6: return 1;   /* standard (composite) */
    default: return 0;  /* none */
    }
}

static uint32_t read_smc_video_mode(void)
{
    uint8_t av = 7;     /* "no cable" if the SMC doesn't answer */
    smbus_read_byte(SMBUS_ADDR_SMC, 0x04, &av);    /* SMC AV pack register */
    return av;
}

static uint32_t query_dword(uint32_t index, uint32_t fallback)
{
    query_setting_fn query = (query_setting_fn)xbox_export_address(24);
    uint32_t type, value = 0, length = 0;
    if (!query || query(index, &type, &value, sizeof value, &length) != 0 ||
        length != sizeof value) {
        return fallback;
    }
    return value;
}

static void STDCALL av_send_tv_encoder_option(uint32_t register_base,
                                              uint32_t option, uint32_t param,
                                              uint32_t *result)
{
    (void)register_base;
    uint32_t value = 0;
    switch (option) {
    case AV_QUERY_AV_CAPABILITIES: {
        uint32_t region = query_dword(0x103, AV_DEFAULT_REGION); /* factory AV region */
        uint32_t user = query_dword(0x08, 0);                    /* XC_VIDEO */
        value = av_pack(read_smc_video_mode()) |
                (region & (AV_STANDARD_MASK | AV_REFRESH_MASK)) |
                (user & ~(AV_STANDARD_MASK | AV_PACK_MASK));
        break;
    }
    case 1:  /* macrovision mode */
    case 9:  /* blank screen */
    case 10: /* macrovision commit */
    case 11: /* flicker filter */
    case 12: /* zero mode */
    case 14: /* luma filter */
    case 18: /* CGMS */
    case 19: /* widescreen */
        break;       /* encoder settings: no visible effect in the emulator */
    case 15: /* guess field */
        if (!logged_field_query) {
            logged_field_query = true;
            kprintf("  [kernel] TV encoder field query: param=%08x result=%u\n", param, value);
        }
        break;
    default: {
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
        break;
    }
    }
    if (result) {
        *result = value;
    }
}

/* Instance memory is the GPU's own area at the top of RAM. Reserve the
 * requested pages independently of the lifetime of the firmware display.
 * Returns the end of the area through the RAM alias, where the kernel
 * keeps all memory it hands to the GPU driver. */
static uint32_t STDCALL mm_claim_gpu_instance_memory(uint32_t bytes,
                                                     uint32_t *padding)
{
    if (padding) {
        *padding = 0;
    }
    if (!video_claim_instance(bytes)) {
        kprintf("  [kernel] GPU instance memory of %u bytes is unavailable\n",
                bytes);
        return 0;
    }
    return MM_RAM_ALIAS + mm_ram_bytes();
}

static void STDCALL mm_lock_unlock_buffer_pages(uint32_t base, uint32_t bytes,
                                                uint8_t unlock)
{
    if (unlock || !bytes || bytes - 1 > UINT32_MAX - base) {
        return;
    }
    uint32_t last = base + bytes - 1;
    uint32_t addr = base < MM_RESERVE_BASE ? MM_RESERVE_BASE :
                    base & ~(MM_PAGE_SIZE - 1);
    for (; addr <= last && addr < MM_RESERVE_LIMIT; addr += MM_PAGE_SIZE) {
        mm_physical(addr);
    }
}

static void STDCALL mm_lock_unlock_physical_page(uint32_t physical,
                                                 uint8_t unlock)
{
    if (!unlock) {
        mm_pin_frame(physical);
    }
}

static void STDCALL mm_persist_contiguous_memory(uint32_t base, uint32_t bytes,
                                                 uint8_t persist)
{
    (void)base; (void)bytes; (void)persist;
}

void xbox_gpu_finish(void)
{
    logged_count = 0;
    logged_field_query = false;
}

uint32_t xbox_gpu_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 2:   return (uint32_t)av_send_tv_encoder_option;
    case 168: return (uint32_t)mm_claim_gpu_instance_memory;
    case 175: return (uint32_t)mm_lock_unlock_buffer_pages;
    case 176: return (uint32_t)mm_lock_unlock_physical_page;
    case 178: return (uint32_t)mm_persist_contiguous_memory;
    case 356:
        hal_boot_smc_video_mode = read_smc_video_mode();
        return (uint32_t)&hal_boot_smc_video_mode;
    default:  return 0;
    }
}
