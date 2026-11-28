/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "xbox-exports.h"
#include "xbox-disc-io.h"
#include "xbox-thread.h"
#include "fb.h"
#include "homebrew.h"
#include "kheap.h"
#include "mm.h"
#include "pci.h"
#include "sched.h"
#include "timer.h"
#include "video.h"
#include <stddef.h>

/* ABI and ordinals from XboxDev/nxdk's public xboxkrnl headers and .def. */
#define STDCALL __attribute__((stdcall))
#define STATUS_NOT_SUPPORTED 0xC00000BBu
#define MODE_640_480P 0x88070701u
#define FORMAT_A8R8G8B8 0x12u

static struct {
    void *base;
    uint32_t pages;
} allocations[16];
static uint32_t *boot_pixels;
static void *saved_video_data;

struct ansi_string {
    uint16_t length, maximum_length;
    const char *buffer;
};

static void STDCALL init_ansi_string(struct ansi_string *string, const char *source)
{
    uint16_t length = 0;
    while (source && length < UINT16_MAX - 1 && source[length]) {
        length++;
    }
    *string = (struct ansi_string){
        length, source ? length + 1 : 0, source,
    };
}

/* Preserve the kernel heap's 16-byte alignment at the returned address. */
struct pool_block {
    struct pool_block *next;
    uint32_t size;
    _Alignas(16) uint8_t data[];
};

static struct pool_block *pool_blocks;

static void *STDCALL allocate_pool(uint32_t bytes)
{
    if (!bytes || bytes > UINT32_MAX - sizeof(struct pool_block)) {
        return NULL;
    }
    struct pool_block *block = kmalloc(sizeof(*block) + bytes);
    if (!block) {
        return NULL;
    }
    block->size = bytes;
    sched_preempt_disable();
    block->next = pool_blocks;
    pool_blocks = block;
    sched_preempt_enable();
    return block->data;
}

static void *STDCALL allocate_pool_tagged(uint32_t bytes, uint32_t tag)
{
    (void)tag;
    return allocate_pool(bytes);
}

static uint32_t STDCALL pool_block_size(const void *address)
{
    uint32_t size = 0;
    sched_preempt_disable();
    for (struct pool_block *block = pool_blocks; block; block = block->next) {
        if (block->data == address) {
            size = block->size;
            break;
        }
    }
    sched_preempt_enable();
    return size;
}

static void STDCALL free_pool(void *address)
{
    if (!address) {
        return;
    }
    sched_preempt_disable();
    struct pool_block **link = &pool_blocks;
    while (*link && (*link)->data != address) {
        link = &(*link)->next;
    }
    struct pool_block *block = *link;
    if (block) {
        *link = block->next;
    }
    sched_preempt_enable();
    kfree(block);
}

static uint32_t STDCALL yield_execution(void)
{
    sched_yield();
    return 0;
}

static uint32_t STDCALL compare_memory_ulong(const uint32_t *source,
                                             uint32_t bytes, uint32_t pattern)
{
    if (((uintptr_t)source | bytes) & 3u) {
        return 0;
    }
    uint32_t count = 0;
    while (count < bytes / sizeof(*source) && source[count] == pattern) {
        count++;
    }
    return count * sizeof(*source);
}

static unsigned ascii_upper(unsigned ch)
{
    return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch;
}

static uint8_t STDCALL equal_string(const struct ansi_string *left,
                                    const struct ansi_string *right,
                                    uint8_t insensitive)
{
    if (left->length != right->length) {
        return 0;
    }
    for (unsigned i = 0; i < left->length; i++) {
        unsigned a = (uint8_t)left->buffer[i];
        unsigned b = (uint8_t)right->buffer[i];
        if (a != b && (!insensitive || ascii_upper(a) != ascii_upper(b))) {
            return 0;
        }
    }
    return 1;
}

static void *STDCALL get_saved_video_data(void)
{
    return saved_video_data;
}

static void STDCALL set_saved_video_data(void *address)
{
    saved_video_data = address;
}


static void restore_scanout(void)
{
    if (boot_pixels) {
        sched_preempt_disable();
        g_fb.pixels = boot_pixels;
        video_set_scanout((uintptr_t)boot_pixels);
        boot_pixels = NULL;
        fb_set_title_active(0);
        boot_screen_restore();
        sched_preempt_enable();
    }
}

static void *STDCALL allocate_contiguous(uint32_t bytes)
{
    if (!bytes) {
        return NULL;
    }
    uint32_t pages = (bytes - 1) / MM_PAGE_SIZE + 1;
    sched_preempt_disable();
    for (unsigned i = 0; i < sizeof(allocations) / sizeof(allocations[0]); i++) {
        if (!allocations[i].base) {
            void *base = mm_alloc_pages(pages);
            if (base) {
                allocations[i].base = base;
                allocations[i].pages = pages;
            }
            sched_preempt_enable();
            return base;
        }
    }
    sched_preempt_enable();
    return NULL;
}

static void STDCALL free_contiguous(void *base)
{
    if (!base) {
        return;
    }
    sched_preempt_disable();
    for (unsigned i = 0; i < sizeof(allocations) / sizeof(allocations[0]); i++) {
        if (allocations[i].base == base) {
            if (boot_pixels && g_fb.pixels == base) {
                restore_scanout();
            }
            mm_free_pages(base, allocations[i].pages);
            allocations[i].base = NULL;
            break;
        }
    }
    sched_preempt_enable();
}

static uint32_t STDCALL set_display_mode(void *registers, uint32_t step,
                                         uint32_t mode, uint32_t format,
                                         uint32_t pitch, uint32_t frame)
{
    if ((uintptr_t)registers != pci_bar_address(1, 0, 0, 0) || step ||
        mode != MODE_640_480P || format != FORMAT_A8R8G8B8 ||
        g_fb.width != 640 || g_fb.height != 480 || pitch != g_fb.pitch) {
        return UINT32_MAX;
    }

    uint32_t pages = (pitch * g_fb.height + MM_PAGE_SIZE - 1) / MM_PAGE_SIZE;
    sched_preempt_disable();
    for (unsigned i = 0; i < sizeof(allocations) / sizeof(allocations[0]); i++) {
        if (frame && (uintptr_t)allocations[i].base == frame &&
            allocations[i].pages >= pages) {
            if (!boot_pixels) {
                boot_pixels = g_fb.pixels;
            }
            fb_set_title_active(1);
            g_fb.pixels = (uint32_t *)(uintptr_t)frame;
            fb_flush();
            video_set_scanout(frame);
            sched_preempt_enable();
            return 0;
        }
    }
    sched_preempt_enable();
    return UINT32_MAX;
}

static void STDCALL pci_space(uint32_t bus, uint32_t slot, uint32_t reg,
                              uint8_t *buffer, uint32_t length, uint8_t write)
{
    if (write || !buffer || bus > 255 || slot > 255 ||
        reg > 256 || length > 256 - reg) {
        return;
    }
    sched_preempt_disable();
    while (length) {
        uint32_t word = pci_read32(bus, slot & 31, slot >> 5, reg & ~3u);
        do {
            *buffer++ = word >> ((reg & 3u) * 8);
            reg++;
            length--;
        } while (length && (reg & 3u));
    }
    sched_preempt_enable();
}

static uint32_t STDCALL delay_thread(int8_t mode, uint8_t alertable,
                                    const int64_t *interval)
{
    if (mode || alertable || !interval ||
        *interval < -(int64_t)UINT32_MAX || *interval > 0) {
        return STATUS_NOT_SUPPORTED;
    }
    uint32_t units = (uint32_t)-*interval;
    sched_sleep(units / 10000u + (units % 10000u != 0));
    return 0;
}

static uintptr_t STDCALL physical_address(const void *address)
{
    return (uintptr_t)address; /* Kernel RAM is identity-mapped. */
}

uint32_t xbox_export_address(uint32_t ordinal)
{
    switch (ordinal) {
    case 1: return (uintptr_t)get_saved_video_data;
    case 3: return (uintptr_t)set_display_mode;
    case 4: return (uintptr_t)set_saved_video_data;
    case 14: return (uintptr_t)allocate_pool;
    case 15: return (uintptr_t)allocate_pool_tagged;
    case 17: return (uintptr_t)free_pool;
    case 23: return (uintptr_t)pool_block_size;
    case 46: return (uintptr_t)pci_space;
    case 99: return (uintptr_t)delay_thread;
    case 156: return (uintptr_t)&fw_tick_count;
    case 165: return (uintptr_t)allocate_contiguous;
    case 171: return (uintptr_t)free_contiguous;
    case 173: return (uintptr_t)physical_address;
    case 238: return (uintptr_t)yield_execution;
    case 269: return (uintptr_t)compare_memory_ulong;
    case 279: return (uintptr_t)equal_string;
    case 289: return (uintptr_t)init_ansi_string;
    default: {
        uint32_t thread = xbox_thread_export(ordinal);
        return thread ? thread : xbox_disc_export(ordinal);
    }
    }
}

void xbox_exports_finish(void)
{
    restore_scanout();
    saved_video_data = NULL;
    while (pool_blocks) {
        free_pool(pool_blocks->data);
    }
    for (unsigned i = 0; i < sizeof(allocations) / sizeof(allocations[0]); i++) {
        free_contiguous(allocations[i].base);
    }
}
