/* SPDX-License-Identifier: GPL-2.0-or-later */
/* XBE TLS directory and the Xbox FS/KPCR/KTHREAD ABI documented by
 * XboxDevWiki, nxdk's xboxkrnl.h and Cxbx-Reloaded's EmuFS offsets. */
#include "xbe-tls.h"
#include "console.h"
#include "mm.h"
#include <stdbool.h>
#include <stddef.h>

#define MAX_TLS_BYTES (1u << 20)
#define TLS_SELECTOR 0x18
#define FLAT_SELECTOR 0x10

struct tls_directory {
    uint32_t start, end, index, callbacks, zero_fill, characteristics;
};

/* KTHREAD.TlsData points at a dword that holds the address of the TLS
 * data, and the data starts right after it, 16-byte aligned: thread
 * startup code finds the data at TlsData + 4 (nxdk's WinapiThreadStartup
 * asserts both). The padding puts the dword just below the aligned data. */
struct title_env {
    struct title_pcr pcr;
    uint8_t reserved[12];
    uint32_t tls_vector;
    _Alignas(16) uint8_t tls_data[];
};
_Static_assert(offsetof(struct title_env, tls_data) ==
               offsetof(struct title_env, tls_vector) + sizeof(uint32_t),
               "TLS data follows the TlsData dword");
_Static_assert(offsetof(struct title_env, tls_data) % 16 == 0, "TLS data alignment");

_Static_assert(offsetof(struct title_pcr, prcb) == 0x20, "KPCR Prcb");
_Static_assert(offsetof(struct title_pcr, irql) == 0x24, "KPCR Irql");
_Static_assert(offsetof(struct title_pcr, prcb_data.current_thread) == 0x28, "KPCR CurrentThread");
_Static_assert(offsetof(struct title_pcr, prcb_data.dpc_list) == 0x50, "KPCR DpcListHead");
_Static_assert(offsetof(struct title_pcr, prcb_data.dpc_active) == 0x58, "KPCR DpcRoutineActive");
_Static_assert(sizeof(struct title_pcr) == 0x280, "KPCR");
_Static_assert(offsetof(struct title_thread, tls) == 0x28, "KTHREAD ABI");
_Static_assert(offsetof(struct title_thread, priority) == 0x32, "KTHREAD Priority");
_Static_assert(offsetof(struct title_thread, base_priority) == 0x70, "KTHREAD BasePriority");
_Static_assert(offsetof(struct title_thread, suspend_count) == 0x75, "KTHREAD SuspendCount");
_Static_assert(offsetof(struct title_thread, id) == 0x12c, "ETHREAD UniqueThread");
_Static_assert(sizeof(struct title_thread) == 0x140, "ETHREAD");
_Static_assert(offsetof(struct xbe_tls, object) == 16, "OBJECT_HEADER Body");

extern uint32_t xbe_fs_descriptor[17][2];
static struct title_pcr *pcr_by_slot[sizeof(xbe_fs_descriptor) / sizeof(xbe_fs_descriptor[0])];

struct title_pcr *xbe_tls_pcr(uint16_t selector)
{
    unsigned index = ((unsigned)selector - TLS_SELECTOR) / 8;
    return !(selector & 7) && index < sizeof(pcr_by_slot) / sizeof(pcr_by_slot[0])
        ? pcr_by_slot[index] : NULL;
}

static bool inside(uint32_t base, uint32_t size, uint32_t addr, uint32_t bytes)
{
    return addr >= base && addr - base <= size && bytes <= size - (addr - base);
}

enum xbe_result xbe_tls_prepare(struct xbe_tls *thread, uint32_t base,
                               uint32_t image_size, uint32_t directory,
                               void *stack, void *top, unsigned slot, uint32_t minimum)
{
    /* Every title gets a processor block at FS, even without TLS data:
     * FS:[0] is its exception handler chain. */
    if (slot >= sizeof(pcr_by_slot) / sizeof(pcr_by_slot[0])) {
        return XBE_FORMAT;
    }
    thread->selector = FLAT_SELECTOR;
    thread->stack_top = top;
    if (directory && !inside(base, image_size, directory, sizeof(struct tls_directory))) {
        return XBE_FORMAT;
    }
    struct tls_directory tls = {0};
    if (directory) {
        tls = *(const struct tls_directory *)(uintptr_t)directory;
    }
    if (tls.end < tls.start ||
        ((tls.start || tls.end) &&
         !inside(base, image_size, tls.start, tls.end - tls.start)) ||
        (directory && !inside(base, image_size, tls.index, sizeof(uint32_t)))) {
        kprintf("  XBE: TLS template or index is out of range\n");
        return XBE_FORMAT;
    }
    if (tls.callbacks) {
        if (!inside(base, image_size, tls.callbacks, sizeof(uint32_t))) {
            return XBE_FORMAT;
        }
        if (*(const uint32_t *)(uintptr_t)tls.callbacks) {
            kprintf("  XBE: TLS callbacks are unsupported\n");
            return XBE_UNSUPPORTED;
        }
    }
    uint32_t raw = tls.end - tls.start;
    if (minimum > MAX_TLS_BYTES || raw > MAX_TLS_BYTES || tls.zero_fill > MAX_TLS_BYTES - raw) {
        return XBE_UNSUPPORTED;
    }
    uint32_t data = raw + tls.zero_fill;
    if (minimum > data) {
        data = minimum;
    }
    uint32_t pages = (sizeof(struct title_env) + data +
                      MM_PAGE_SIZE - 1) / MM_PAGE_SIZE;
    struct title_env *env = mm_alloc_kernel_pages(pages);
    if (!env) {
        return XBE_NO_MEMORY;
    }

    const uint8_t *template = (const uint8_t *)(uintptr_t)tls.start;
    for (uint32_t i = 0; i < raw; i++) {
        env->tls_data[i] = template[i];
    }
    if (directory) {
        *(uint32_t *)(uintptr_t)tls.index = 0;
    }
    env->tls_vector = (uintptr_t)env->tls_data;
    thread->object.tls = &env->tls_vector;
    /* Titles reach TLS through FS:[4], NT_TIB.StackBase, as the TLS
     * vector (nxdk's _tls_array.s: __tls_array = 0x04). As on the console,
     * the vector sits at the top of the thread's stack and StackBase
     * points at it; the stack itself starts below. */
    uint32_t *vector = (uint32_t *)((uintptr_t)top - 16);
    vector[0] = (uintptr_t)env->tls_data;
    vector[1] = vector[2] = vector[3] = 0;
    thread->stack_top = vector;
    thread->object.stack_base = env->pcr.stack_base = vector;
    thread->object.stack_limit = env->pcr.stack_limit = stack;
    env->pcr.exception_list = UINT32_MAX;
    env->pcr.tib_self = env->pcr.self = &env->pcr;
    struct title_prcb *prcb = &env->pcr.prcb_data;
    env->pcr.prcb = prcb;
    prcb->current_thread = &thread->object;
    prcb->dpc_list.next = prcb->dpc_list.prev = &prcb->dpc_list;

    uint32_t address = (uintptr_t)&env->pcr;
    xbe_fs_descriptor[slot][0] = (address << 16) | (sizeof(env->pcr) - 1);
    xbe_fs_descriptor[slot][1] = (address & 0xff000000u) | 0x00409300u |
                           ((address >> 16) & 0xff);
    thread->allocation = env;
    thread->pages = pages;
    thread->selector = TLS_SELECTOR + slot * 8;
    pcr_by_slot[slot] = &env->pcr;
    return XBE_OK;
}

void xbe_tls_release(struct xbe_tls *thread)
{
    if (thread->allocation) {
        unsigned slot = (thread->selector - TLS_SELECTOR) / 8;
        pcr_by_slot[slot] = NULL;
        xbe_fs_descriptor[slot][0] = xbe_fs_descriptor[slot][1] = 0;
        mm_free_pages_later(thread->allocation, thread->pages);
        thread->allocation = NULL;
    }
}
