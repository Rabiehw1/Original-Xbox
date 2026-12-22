/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "xbox-exports.h"
#include "console.h"
#include "xbox-disc-io.h"
#include "xbox-thread.h"
#include "xbox-sync.h"
#include "xbox-memory.h"
#include "xbox-kernel.h"
#include "cpu.h"
#include "fb.h"
#include "gpu.h"
#include "kheap.h"
#include "mm.h"
#include "pci.h"
#include "sched.h"
#include "timer.h"
#include "video.h"
#include <stddef.h>

/* ABI and ordinals from XboxDev/nxdk's public xboxkrnl headers and .def. */
#define STDCALL __attribute__((stdcall))
#define STATUS_BUFFER_OVERFLOW 0x80000005u
#define STATUS_INVALID_PARAMETER_2 0xC00000F0u
#define STATUS_NO_MEMORY 0xC0000017u
#define STATUS_NOT_SUPPORTED 0xC00000BBu
#define MODE_640_480P 0x88070701u
#define FORMAT_A8R8G8B8 0x12u

static uint32_t held_scanout_base;
static uint32_t title_scanout_format;
static void *saved_video_data;

static uint32_t __attribute__((cdecl)) dbg_print(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    kvprintf(format, args);
    va_end(args);
    return 0;
}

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
        kprintf("  [kernel] pool allocation of %u bytes failed (caller %08x)\n",
                bytes, (uint32_t)__builtin_return_address(0));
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

struct unicode_string {
    uint16_t length, maximum_length;
    uint16_t *buffer;
};

static void STDCALL init_unicode_string(struct unicode_string *string,
                                        const uint16_t *source)
{
    uint16_t chars = 0;
    while (source && chars < UINT16_MAX / sizeof(uint16_t) - 1 &&
           source[chars]) {
        chars++;
    }

    *string = (struct unicode_string){
        .length = chars * sizeof(uint16_t),
        .maximum_length = source ? (chars + 1) * sizeof(uint16_t) : 0,
        .buffer = (uint16_t *)source,
    };
}

static uint32_t STDCALL ansi_string_to_unicode(struct unicode_string *target,
                                               const struct ansi_string *source,
                                               uint8_t allocate)
{
    uint32_t length = (uint32_t)source->length * sizeof(uint16_t);
    uint32_t required = length + sizeof(uint16_t);
    if (required > UINT16_MAX) {
        return STATUS_INVALID_PARAMETER_2;
    }

    target->length = length;
    if (allocate) {
        target->maximum_length = required;
        target->buffer = allocate_pool(required);
        if (!target->buffer) {
            return STATUS_NO_MEMORY;
        }
    } else if (required > target->maximum_length) {
        return STATUS_BUFFER_OVERFLOW;
    }

    /* The Xbox single-byte conversion zero-extends each input byte. */
    for (uint32_t i = 0; i < source->length; i++) {
        target->buffer[i] = (uint8_t)source->buffer[i];
    }
    target->buffer[source->length] = 0;
    return 0;
}

static uint32_t STDCALL unicode_string_to_ansi(struct ansi_string *target,
                                               const struct unicode_string *source,
                                               uint8_t allocate)
{
    uint16_t chars = source->length / sizeof(uint16_t);
    target->length = chars;
    uint32_t status = 0;
    if (allocate) {
        target->maximum_length = chars + 1;
        target->buffer = allocate_pool(target->maximum_length);
        if (!target->buffer) {
            return STATUS_NO_MEMORY;
        }
    } else if (chars >= target->maximum_length) {
        if (!target->maximum_length) {
            return STATUS_BUFFER_OVERFLOW;
        }
        chars = target->maximum_length - 1;
        target->length = chars;
        status = STATUS_BUFFER_OVERFLOW;
    }

    char *buffer = (char *)target->buffer;
    for (uint16_t i = 0; i < chars; i++) {
        uint16_t ch = source->buffer[i];
        buffer[i] = ch <= UINT8_MAX ? (char)ch : '?';
    }
    buffer[chars] = 0;
    return status;
}

static void STDCALL free_ansi_string(struct ansi_string *string)
{
    free_pool((void *)string->buffer);
    *string = (struct ansi_string){0};
}

static void STDCALL free_unicode_string(struct unicode_string *string)
{
    free_pool(string->buffer);
    *string = (struct unicode_string){0};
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

static int32_t STDCALL compare_string(const struct ansi_string *left,
                                    const struct ansi_string *right,
                                    uint8_t insensitive)
{
    for (unsigned i = 0; i < left->length && i < right->length; i++) {
        unsigned a = (uint8_t)left->buffer[i];
        unsigned b = (uint8_t)right->buffer[i];
        if (insensitive) {
            a = ascii_upper(a);
            b = ascii_upper(b);
        }
        if (a != b) {
            return (int32_t)a - (int32_t)b;
        }
    }
    return (int32_t)left->length - (int32_t)right->length;
}

static uint8_t STDCALL equal_string(const struct ansi_string *left,
                                    const struct ansi_string *right,
                                    uint8_t insensitive)
{
    return left->length == right->length && !compare_string(left, right, insensitive);
}

static void *STDCALL get_saved_video_data(void)
{
    return saved_video_data;
}

static void STDCALL set_saved_video_data(void *address)
{
    saved_video_data = address;
}


static void release_held_scanout(void)
{
    if (held_scanout_base) {
        xbox_memory_free_contiguous((void *)(uintptr_t)held_scanout_base);
        held_scanout_base = 0;
    }
}

enum scanout_action { SHOW_BOOT, HOLD_TITLE, MOVE_HELD_TITLE };

static void restore_scanout(enum scanout_action action);

/* A title's first big allocation can come before it sets a display mode:
 * move the visible frame out of its allocation so the pages can be reused. */
static bool reclaim_held_scanout(void)
{
    if (!held_scanout_base) {
        return false;
    }
    if (fb_title_active()) {
        restore_scanout(MOVE_HELD_TITLE);
    } else {
        release_held_scanout();
    }
    return held_scanout_base == 0;
}

static void restore_scanout(enum scanout_action action)
{
    sched_preempt_disable();
    if (fb_title_active()) {
        uint32_t scanout = action != SHOW_BOOT ? video_get_scanout() : 0;
        uint32_t scanout_base = scanout ? xbox_memory_scanout_allocation(scanout) : 0;
        if (action == HOLD_TITLE && scanout_base) {
            /* Keep the actual NV2A surface live, including a frame held by
             * the host renderer that has not been copied back to guest RAM. */
            if (held_scanout_base != scanout_base) {
                release_held_scanout();
                held_scanout_base = scanout_base;
            }
            kprintf("  [kernel] holding title scanout %08x for quick reboot\n", scanout);
        } else {
            uint32_t *surface = video_acquire_boot_surface();
            if (!surface) {
                sched_preempt_enable();
                return;
            }
            g_fb.pixels = surface;
            uint32_t pitch = video_set_title_pitch(g_fb.pitch);
            uint32_t bytes = g_fb.pitch * g_fb.height;
            uint32_t source = MM_RAM_ALIAS + scanout;
            /* A compatible linear frame can survive the release in the
             * firmware's own surface. Read through the GPU-shared mapping
             * before giving the original allocation back to the title. */
            bool moved = action == MOVE_HELD_TITLE && scanout_base &&
                         scanout_base == held_scanout_base &&
                         title_scanout_format == FORMAT_A8R8G8B8 &&
                         pitch == g_fb.pitch &&
                         bytes <= mm_ram_bytes() - scanout &&
                         xbox_memory_scanout_allocation(scanout + bytes - 1) == scanout_base &&
                         mm_ram_range_present(source, bytes);
            if (moved) {
                __builtin_memcpy(surface, (const void *)(uintptr_t)source, bytes);
                fb_flush();
            }
            video_set_scanout((uintptr_t)g_fb.pixels);
            release_held_scanout();
            fb_set_title_active(moved);
            if (!moved) {
                boot_screen_restore();
            }
        }
    }
    sched_preempt_enable();
}

void xbox_exports_restore_boot_screen(void)
{
    restore_scanout(SHOW_BOOT);
}

static void *STDCALL allocate_contiguous(uint32_t bytes)
{
    void *base = xbox_memory_allocate_contiguous(bytes);
    if (!base) {
        kprintf("  [kernel] contiguous allocation of %u bytes failed "
                "(caller %08x)\n", bytes, (uint32_t)__builtin_return_address(0));
    }
    return base;
}

static void STDCALL free_contiguous(void *base)
{
    sched_preempt_disable();
    if (fb_title_active() && xbox_memory_scanout_allocation(video_get_scanout()) ==
                       mm_physical((uintptr_t)base)) {
        if (xbox_system_pending_launch_page()) {
            restore_scanout(HOLD_TITLE);
            if (fb_title_active()) {
                held_scanout_base = mm_physical((uintptr_t)base);
                sched_preempt_enable();
                return;
            }
        } else {
            /* Graphics reinitialization can free the old frame before
             * allocating the next one. Blank it until a new scanout
             * arrives instead of reserving a second boot framebuffer. */
            video_blank_freed_scanout();
            if (held_scanout_base == mm_physical((uintptr_t)base)) {
                held_scanout_base = 0;
            }
        }
    }
    xbox_memory_free_contiguous(base);
    sched_preempt_enable();
}

/* Retail titles: Direct3D calls AvSetDisplayMode with its own mode and
 * format, and again for each flip. The emulated encoder needs no
 * programming, so take the frame address -- physical or through the
 * 0x80000000 RAM alias -- stop the firmware console from drawing, and scan
 * out that frame. The first few distinct calls are logged. */
static uint32_t retail_display_mode(void *registers, uint32_t step,
                                    uint32_t mode, uint32_t format,
                                    uint32_t pitch, uint32_t frame)
{
    static uint32_t logged;
    static uint32_t last_mode = UINT32_MAX, last_format, last_pitch;
    if (logged < 6 && (mode != last_mode || format != last_format ||
                       pitch != last_pitch)) {
        logged++;
        last_mode = mode;
        last_format = format;
        last_pitch = pitch;
        kprintf("  [kernel] AvSetDisplayMode regs=%08x step=%u mode=%08x "
                "format=%08x pitch=%u frame=%08x\n", (uint32_t)registers, step,
                mode, format, pitch, frame);
    }
    uint32_t physical = frame & 0x7FFFFFFFu;
    uint32_t ram = mm_ram_bytes();
    if (!g_gpu.present || !physical || physical >= ram || pitch < 8 || pitch % 8 ||
        pitch > 0x4000u || g_fb.height > (ram - physical) / pitch) {
        return UINT32_MAX;
    }
    sched_preempt_disable();
    fb_set_title_active(1);
    g_fb.pixels = NULL;
    static bool reported;
    if (!reported) {
        reported = true;
        video_report_crtc();
    }
    if (pitch >= 8 && pitch % 8 == 0 && pitch <= 0x4000) {
        uint32_t before = video_set_title_pitch(pitch);
        static uint32_t last_before;
        if (before != pitch && before != last_before) {
            last_before = before;
            kprintf("  [kernel] CRTC pitch was %u, set to %u\n", before, pitch);
        }
    }
    title_scanout_format = format;
    video_set_scanout(physical);
    video_release_boot_surface(physical, pitch * g_fb.height);
    if (held_scanout_base && xbox_memory_scanout_allocation(physical) != held_scanout_base) {
        release_held_scanout();
    }
    sched_preempt_enable();
    return 0;
}

static uint32_t STDCALL set_display_mode(void *registers, uint32_t step,
                                         uint32_t mode, uint32_t format,
                                         uint32_t pitch, uint32_t frame)
{
    if ((uintptr_t)registers != pci_bar_address(1, 0, 0, 0) || step ||
        mode != MODE_640_480P || format != FORMAT_A8R8G8B8 ||
        g_fb.width != 640 || g_fb.height != 480 || pitch != g_fb.pitch) {
        return retail_display_mode(registers, step, mode, format, pitch, frame);
    }

    sched_preempt_disable();
    if (!xbox_memory_has_framebuffer(frame, pitch * g_fb.height)) {
        sched_preempt_enable();
        return UINT32_MAX;
    }
    fb_set_title_active(1);
    g_fb.pixels = (uint32_t *)(uintptr_t)frame;
    fb_flush();
    uint32_t physical = mm_physical(frame);
    title_scanout_format = format;
    video_set_scanout(physical);
    video_release_boot_surface(physical, pitch * g_fb.height);
    if (held_scanout_base && physical != held_scanout_base) {
        release_held_scanout();
    }
    sched_preempt_enable();
    return 0;
}

static void STDCALL pci_space(uint32_t bus, uint32_t slot, uint32_t reg,
                              uint8_t *buffer, uint32_t length, uint8_t write)
{
    if (!buffer || bus > 255 || slot > 255 ||
        reg > 256 || length > 256 - reg) {
        return;
    }
    if (write) {
        while (length) {
            if ((reg & 3u) == 0 && length >= 4) {
                uint32_t value = (uint32_t)buffer[0] | (uint32_t)buffer[1] << 8 |
                                 (uint32_t)buffer[2] << 16 | (uint32_t)buffer[3] << 24;
                pci_write32(bus, slot & 31, slot >> 5, reg, value);
                buffer += 4;
                reg += 4;
                length -= 4;
            } else if ((reg & 1u) == 0 && length >= 2) {
                pci_write16(bus, slot & 31, slot >> 5, reg,
                            (uint16_t)buffer[0] | (uint16_t)buffer[1] << 8);
                buffer += 2;
                reg += 2;
                length -= 2;
            } else {
                pci_write8(bus, slot & 31, slot >> 5, reg++, *buffer++);
                length--;
            }
        }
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
    cpu_irq_restore(xbox_sync_take_wait_flags(cpu_irq_save()));
    if (mode < 0 || mode > 1 || !interval) {
        return STATUS_NOT_SUPPORTED;
    }
    uint32_t ms = xbox_timeout_ms(interval);
    if (alertable) {
        return xbox_thread_alertable_sleep(ms);
    }
    sched_sleep(ms);
    return 0;
}

static uintptr_t STDCALL physical_address(const void *address)
{
    return mm_physical((uintptr_t)address);
}

/* xbox-interlocked.asm (fastcall) */
void xbox_interlocked_compare_exchange(void);
void xbox_interlocked_decrement(void);
void xbox_interlocked_increment(void);
void xbox_interlocked_exchange(void);
void xbox_interlocked_exchange_add(void);

uint32_t xbox_export_address(uint32_t ordinal)
{
    switch (ordinal) {
    case 1: return (uintptr_t)get_saved_video_data;
    case 3: return (uintptr_t)set_display_mode;
    case 4: return (uintptr_t)set_saved_video_data;
    case 8: return (uintptr_t)dbg_print;
    case 14: return (uintptr_t)allocate_pool;
    case 15: return (uintptr_t)allocate_pool_tagged;
    case 17: return (uintptr_t)free_pool;
    case 23: return (uintptr_t)pool_block_size;
    case 46: return (uintptr_t)pci_space;
    case 51: return (uintptr_t)xbox_interlocked_compare_exchange;
    case 52: return (uintptr_t)xbox_interlocked_decrement;
    case 53: return (uintptr_t)xbox_interlocked_increment;
    case 54: return (uintptr_t)xbox_interlocked_exchange;
    case 55: return (uintptr_t)xbox_interlocked_exchange_add;
    case 99: return (uintptr_t)delay_thread;
    case 156: return (uintptr_t)&fw_tick_count;
    case 157: {
        /* KeTimeIncrement is the tick length in 100 ns units. Keep data
         * exports in RAM so the call tracer never wraps them as code. */
        static uint32_t increment = 10000000u / TIMER_HZ;
        return (uintptr_t)&increment;
    }
    case 165: return (uintptr_t)allocate_contiguous;
    case 171: return (uintptr_t)free_contiguous;
    case 173: return (uintptr_t)physical_address;
    case 238: return (uintptr_t)yield_execution;
    case 260: return (uintptr_t)ansi_string_to_unicode;
    case 269: return (uintptr_t)compare_memory_ulong;
    case 270: return (uintptr_t)compare_string;
    case 279: return (uintptr_t)equal_string;
    case 286: return (uintptr_t)free_ansi_string;
    case 287: return (uintptr_t)free_unicode_string;
    case 289: return (uintptr_t)init_ansi_string;
    case 290: return (uintptr_t)init_unicode_string;
    case 308: return (uintptr_t)unicode_string_to_ansi;
    default: {
        uint32_t thread = xbox_thread_export(ordinal);
        if (thread) {
            return thread;
        }
        uint32_t sync = xbox_sync_export(ordinal);
        if (sync) {
            return sync;
        }
        uint32_t memory = xbox_memory_export(ordinal);
        if (memory) {
            return memory;
        }
        uint32_t kernel = xbox_kernel_export(ordinal);
        return kernel ? kernel : xbox_disc_export(ordinal);
    }
    }
}

void xbox_exports_finish(void)
{
    xbox_sync_finish();
    /* Keep an active title surface live while returning the rest of its
     * pages. A firmware screen may need to allocate a new backing run. */
    restore_scanout(HOLD_TITLE);
    saved_video_data = NULL;
    while (pool_blocks) {
        free_pool(pool_blocks->data);
    }
    xbox_memory_finish(xbox_system_pending_launch_page(), held_scanout_base);
    if (!xbox_system_pending_launch_page()) {
        restore_scanout(SHOW_BOOT);
    }
    xbox_memory_set_reclaim(reclaim_held_scanout);
    uint32_t trimmed = kheap_trim();
    if (trimmed) {
        kprintf("  [kernel] returned %u empty heap pages\n", trimmed);
    }
}
