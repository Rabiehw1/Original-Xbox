/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Public Xbox memory ABI from nxdk xboxkrnl.h.
 *
 * Runs are kept by allocation address. Contiguous memory is handed out
 * through the RAM alias at MM_RAM_ALIAS, as on the console: titles turn
 * GPU addresses back into pointers by adding the alias base, and compare
 * them with pointers from these calls. Every call here accepts either
 * address of a page. */
#include "console.h"
#include "kheap.h"
#include "xbox-memory.h"
#include "kernel-image.h"
#include "mm.h"
#include "sched.h"
#include "xbox-calltrace.h"
#include "timer.h"
#include <stddef.h>

#define STDCALL __attribute__((stdcall))
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_NO_MEMORY 0xc0000017u
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_CONFLICTING_ADDRESSES 0xc0000018u
#define STATUS_NOT_COMMITTED 0xc000002du
#define PAGE_MASK (MM_PAGE_SIZE - 1)
#define PAGE_NOACCESS 1u
#define PAGE_READONLY 2u
#define PAGE_READWRITE 4u
#define PAGE_EXECUTE_READ 0x20u
#define PAGE_EXECUTE_READWRITE 0x40u
#define PAGE_NOCACHE 0x200u
#define PAGE_WRITECOMBINE 0x400u
/* Cache attributes: write-combined pages are mapped uncached, the closest
 * page type available without PAT. */
#define PAGE_CACHE_BITS (PAGE_NOCACHE | PAGE_WRITECOMBINE)
#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_DECOMMIT 0x4000u
#define MEM_RELEASE 0x8000u
#define MEM_FREE 0x10000u
#define MEM_PRIVATE 0x20000u
#define MEM_IMAGE 0x1000000u
#define MEM_TOP_DOWN 0x100000u
#define MEM_NOZERO 0x800000u   /* Xbox: contents need not be zeroed */

enum memory_kind { VIRTUAL, CONTIGUOUS, SYSTEM, KERNEL_STACK };

struct memory_run {
    uint32_t base, bytes, initial_protect;
    enum memory_kind kind;
    uint32_t caller;  /* title call site that made it (crash reports) */
};

struct memory_information {
    uint32_t base, allocation_base, allocation_protect, bytes, state, protect, type;
};

/* Titles can hold hundreds of independent one-page allocations while
 * loading a level. Keep the larger run table out of the title mapping. */
static struct memory_run initial_runs[3072] FW_PRIVATE_BSS;

struct memory_run_block {
    struct memory_run_block *next;
    struct memory_run *slots;
    unsigned count;
};

#define EXTRA_RUNS_PER_PAGE \
    ((MM_PAGE_SIZE - sizeof(struct memory_run_block)) / sizeof(struct memory_run))

struct memory_run_page {
    struct memory_run_block block;
    struct memory_run slots[EXTRA_RUNS_PER_PAGE];
};

_Static_assert(sizeof(struct memory_run_page) <= MM_PAGE_SIZE,
               "allocation bookkeeping must fit in one page");

static struct memory_run_block run_table = {
    .slots = initial_runs,
    .count = sizeof(initial_runs) / sizeof(initial_runs[0]),
};

struct memory_run_cursor {
    struct memory_run_block *block;
    unsigned index;
};

static struct memory_run *next_run(struct memory_run_cursor *cursor)
{
    if (cursor->block && cursor->index == cursor->block->count) {
        cursor->block = cursor->block->next;
        cursor->index = 0;
    }
    return cursor->block ? &cursor->block->slots[cursor->index++] : NULL;
}
static uint32_t contiguous_failures[2];
static const char *const kind_names[] = {"virtual", "contiguous", "system", "kernel stack"};

/* Large title allocations and frees, as they happen, so a crash report can
 * show which blocks a title kept. Kernel bookkeeping only. */
#define JOURNAL_MIN_BYTES (64u << 10)  /* contiguous; virtual: every call */
#define JOURNAL_LINES 1500u
static unsigned journal_lines;

static void journal(const char *what, enum memory_kind kind, uint32_t base,
                    uint32_t bytes, uint32_t caller)
{
    if (kind != VIRTUAL && bytes < JOURNAL_MIN_BYTES) {
        return;
    }
    if (journal_lines++ >= JOURNAL_LINES) {
        if (journal_lines == JOURNAL_LINES + 1) {
            kprintf("  [mem] journal full; later blocks are only in the crash "
                    "report\n");
        }
        return;
    }
    kprintf("  [mem] %s %s %u KiB at %08x, caller %08x task %u, %u pages free, "
            "%u ms\n", what, kind_names[kind], bytes >> 10, base, caller,
            sched_current_id(), mm_free_page_count(), timer_ticks());
}

/* True if the title committed this RAM page (wait probe). */
bool xbox_memory_title_frame(uint32_t frame)
{
    return frame < sizeof(mm_page_protect) / sizeof(mm_page_protect[0]) &&
           mm_page_protect[frame] != 0;
}

static uint32_t run_address(uint32_t address)
{
    return mm_system_address(address) || mm_reserve_address(address) ?
           address : mm_physical(address);
}

static uint32_t run_mapping(const struct memory_run *run, uint32_t address)
{
    return run->kind == CONTIGUOUS ? MM_RAM_ALIAS + address : address;
}

static uint16_t *protection_at(uint32_t address)
{
    return &mm_page_protect[mm_lookup_physical(address) / MM_PAGE_SIZE];
}

static uint32_t page_protection(uint32_t address)
{
    if (mm_reserve_address(address) && !mm_lookup_physical(address)) {
        return mm_zero_protection(address);
    }
    return *protection_at(address);
}

static bool valid_protect(uint32_t protect)
{
    if ((protect & PAGE_CACHE_BITS) == PAGE_CACHE_BITS) {
        return false;
    }
    switch (protect & ~PAGE_CACHE_BITS) {
    case PAGE_NOACCESS:
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
        return true;
    default:
        return false;
    }
}

static uint32_t round_bytes(uint32_t bytes)
{
    return bytes && bytes <= MM_MAX_RAM_BYTES ?
           (bytes + PAGE_MASK) & ~PAGE_MASK : 0;
}

static struct memory_run *find_run(uint32_t address)
{
    struct memory_run_cursor cursor = { .block = &run_table };
    for (struct memory_run *run; (run = next_run(&cursor));) {
        if (run->base && address >= run->base && address - run->base < run->bytes) {
            return run;
        }
    }
    return NULL;
}

static struct memory_run *free_slot(void)
{
    struct memory_run_cursor cursor = { .block = &run_table };
    for (struct memory_run *run; (run = next_run(&cursor));) {
        if (!run->base) {
            return run;
        }
    }

    /* Small allocations may exhaust the inline records before RAM fills.
     * Use the kernel page allocator directly to avoid tracking this page
     * as a title allocation and recursively looking for another record. */
    struct memory_run_page *page = mm_alloc_system_pages(1);
    if (!page) {
        return NULL;
    }
    page->block.slots = page->slots;
    page->block.count = EXTRA_RUNS_PER_PAGE;
    struct memory_run_block *tail = &run_table;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = &page->block;
    kprintf("  [mem] added %u allocation records\n", page->block.count);
    return page->slots;
}

static void protect_page(uint32_t address, uint32_t protect)
{
    uint32_t mode = protect & ~PAGE_CACHE_BITS;
    if (mm_zero_protection(address)) {
        mm_protect_zero(address, protect, mode != PAGE_NOACCESS,
                        mode == PAGE_READWRITE || mode == PAGE_EXECUTE_READWRITE,
                        (protect & PAGE_CACHE_BITS) != 0);
        return;
    }
    mm_set_page_access(address, mode != 0 && mode != PAGE_NOACCESS,
                        mode == PAGE_READWRITE || mode == PAGE_EXECUTE_READWRITE,
                        (protect & PAGE_CACHE_BITS) != 0);
    *protection_at(address) = protect;
}

static void set_pages(uint32_t base, uint32_t bytes, uint32_t protect, bool clear_new)
{
    for (uint32_t off = 0; off < bytes; off += MM_PAGE_SIZE) {
        uint32_t address = base + off;
        if (!protect && mm_reserve_address(address)) {
            if (mm_lookup_physical(address)) {
                *protection_at(address) = 0;
            }
            mm_unback_reserve_page(address);
            continue;
        }
        if (clear_new && !page_protection(address)) {
            mm_set_page_access(address, true, true, false);
            uint32_t *words = (uint32_t *)(uintptr_t)address;
            for (unsigned w = 0; w < MM_PAGE_SIZE / sizeof(*words); w++) {
                words[w] = 0;
            }
        }
        protect_page(address, protect);
    }
}

static void release_pages(uint32_t base, uint32_t bytes, enum memory_kind kind)
{
    if (mm_reserve_address(base)) {
        set_pages(base, bytes, 0, false);
        return;
    }
    for (uint32_t i = 0; i < bytes; i += MM_PAGE_SIZE) {
        uint32_t address = kind == CONTIGUOUS ? MM_RAM_ALIAS + base + i : base + i;
        mm_set_page_access(address, true, true, false);
        *protection_at(address) = 0;
    }
    if (kind == SYSTEM || kind == KERNEL_STACK) {
        mm_free_system_pages(base, bytes / MM_PAGE_SIZE);
    } else {
        mm_free_pages((void *)(uintptr_t)base, bytes / MM_PAGE_SIZE);
    }
}

static void release_run(struct memory_run *run)
{
    release_pages(run->base, run->bytes, run->kind);
    *run = (struct memory_run){0};
}

#define POOL_PROBE_RESERVE_PAGES ((2u << 20) / MM_PAGE_SIZE)

static bool (*reclaim_hook)(void);

/* Titles size their main pool by asking for ever smaller blocks until one
 * fits, then allocate GPU buffers, thread stacks and pool from what is left.
 * Keep that much free, as the retail kernel's own fragmentation does. */
static bool too_greedy(uint32_t bytes)
{
    return bytes >= (16u << 20) &&
           mm_free_page_count() < bytes / MM_PAGE_SIZE + POOL_PROBE_RESERVE_PAGES;
}

void xbox_memory_set_reclaim(bool (*reclaim)(void))
{
    reclaim_hook = reclaim;
}

/* Pack a title's large pool against high allocations to limit fragmentation,
 * while leaving space for devices that must allocate below 16 MiB. */
static void *place_contiguous(uint32_t bytes, uint32_t low, uint32_t high,
                              uint32_t alignment)
{
    uint32_t pages = bytes / MM_PAGE_SIZE;
    if (bytes < (16u << 20)) {
        if (bytes >= (64u << 10) && !low && high == UINT32_MAX) {
            return mm_alloc_physical_pages_packed(pages, low, high, alignment);
        }
        return mm_alloc_physical_pages(pages, low, high, alignment, false);
    }
    /* Leave the low physical window available for later bounded allocations. */
    const uint32_t low_window_end = 16u << 20;
    if (low < low_window_end && high >= low_window_end) {
        void *address = mm_alloc_physical_pages(pages, low_window_end, high, alignment, false);
        if (address) {
            return address;
        }
    }
    return mm_alloc_physical_pages(pages, low, high, alignment, true);
}

static void *STDCALL allocate_contiguous_ex(uint32_t bytes, uint32_t low,
                                            uint32_t high, uint32_t alignment,
                                            uint32_t protect)
{
    uint32_t asked = bytes;
    /* Requests are rounded up to whole pages (Microsoft's driver docs,
     * "Allocating System-Space Memory"), and a zero-byte request gets one
     * page too. 007: Everything or Nothing's movie player asks for 0
     * write-combined bytes for its menu background movies; refused, its
     * error path slowly drains the game's own memory pool until loading
     * the text archive fails (garbled text, then a crash). */
    if (!bytes) {
        static unsigned zero_requests;
        if (zero_requests++ < 4) {
            kprintf("  [kernel] contiguous allocation of 0 bytes: one page\n");
        }
        bytes = MM_PAGE_SIZE;
    }
    bytes = round_bytes(bytes);
    if (!bytes || !valid_protect(protect) || low > high ||
        (alignment && (alignment & (alignment - 1)))) {
        kprintf("  [kernel] contiguous allocation refused: %u bytes, %08x-%08x, "
                "alignment %08x, protect %08x\n", asked, low, high, alignment,
                protect);
        return NULL;
    }
    if (alignment < MM_PAGE_SIZE) {
        alignment = MM_PAGE_SIZE;
    }

    sched_preempt_disable();
    struct memory_run *run = free_slot();
    void *address = NULL;
    if (run) {
        if (!too_greedy(bytes)) {
            address = place_contiguous(bytes, low, high, alignment);
            if (!address) {
                /* Empty slabs can split a physical run even when the
                 * total free-page count would cover the allocation. */
                if (bytes >= (4u << 20) ||
                    mm_free_page_count() < bytes / MM_PAGE_SIZE) {
                    kheap_trim();
                }
                address = mm_compact_pages(bytes / MM_PAGE_SIZE, low, high, alignment);
                if (address) {
                    kprintf("  [mem] compacted %u KiB at %08x\n",
                            bytes >> 10, (uintptr_t)address);
                }
            }
        }
        if (!address && bytes >= (4u << 20) && reclaim_hook && reclaim_hook()) {
            kprintf("  [kernel] released the held quick-reboot frame for a "
                    "%u-byte allocation\n", bytes);
            if (!too_greedy(bytes)) {
                address = place_contiguous(bytes, low, high, alignment);
            }
        }
        if (address && bytes >= (16u << 20)) {
            contiguous_failures[0] = 0;  /* log the failures after the probe */
        }
        if (address) {
            *run = (struct memory_run){(uintptr_t)address, bytes, protect, CONTIGUOUS,
                                       xbox_trace_current_caller()};
            address = (void *)(uintptr_t)run_mapping(run, run->base);
            set_pages((uintptr_t)address, bytes, protect, false);
        }
    }
    uint32_t failures = address ? 0 : ++contiguous_failures[run == NULL];
    sched_preempt_enable();
    if (address) {
        journal("+alloc", CONTIGUOUS, (uintptr_t)address, bytes, run->caller);
    }
    if (failures && (failures <= 4 || failures % 256 == 0)) {
        kprintf("  [kernel] contiguous allocation failed: %u bytes, %08x-%08x, "
                "alignment %08x, protect %08x, free pages %u, longest free run %u "
                "(%s, failure %u)\n",
                bytes, low, high, alignment, protect, mm_free_page_count(),
                mm_largest_free_run(),
                run ? "no eligible physical run" : "allocation table full", failures);

    } else if (address && bytes >= (16u << 20)) {
        kprintf("  [kernel] contiguous allocation: %u bytes at %08x (physical %08x)\n",
                bytes, (uintptr_t)address, mm_physical((uintptr_t)address));
    }
    return address;
}

void *xbox_memory_allocate_contiguous(uint32_t bytes)
{
    return allocate_contiguous_ex(bytes, 0, UINT32_MAX, 0, PAGE_READWRITE);
}

bool xbox_memory_has_framebuffer(uint32_t base, uint32_t bytes)
{
    base = mm_physical(base);
    const struct memory_run *run = find_run(base);
    if (!run || run->kind != CONTIGUOUS || run->base != base || bytes > run->bytes) {
        return false;
    }
    for (uint32_t off = 0; off < bytes; off += MM_PAGE_SIZE) {
        uint32_t protect = mm_page_protect[(base + off) / MM_PAGE_SIZE] & ~PAGE_CACHE_BITS;
        if (protect != PAGE_READWRITE && protect != PAGE_EXECUTE_READWRITE) {
            return false;
        }
    }
    return true;
}

void xbox_memory_free_contiguous(void *address)
{
    uint32_t base = mm_physical((uintptr_t)address);
    sched_preempt_disable();
    struct memory_run *run = find_run(base);
    uint32_t bytes = 0;
    if (run && run->kind == CONTIGUOUS && run->base == base) {
        bytes = run->bytes;
        release_run(run);
    }
    sched_preempt_enable();
    journal("-free", CONTIGUOUS, (uintptr_t)address, bytes, xbox_trace_current_caller());
}

static void *allocate_system_run(uint32_t bytes, uint32_t protect, enum memory_kind kind)
{
    bytes = round_bytes(bytes);
    if (!bytes || !valid_protect(protect)) {
        return NULL;
    }
    sched_preempt_disable();
    struct memory_run *run = free_slot();
    void *address = run ? mm_alloc_system_pages(bytes / MM_PAGE_SIZE) : NULL;
    if (address) {
        *run = (struct memory_run){(uintptr_t)address, bytes, protect, kind,
                                   xbox_trace_current_caller()};
        set_pages(run->base, bytes, protect, false);
    }
    sched_preempt_enable();
    return address;
}

static void *STDCALL allocate_system(uint32_t bytes, uint32_t protect)
{
    return allocate_system_run(bytes, protect, SYSTEM);
}

static void *STDCALL create_kernel_stack(uint32_t bytes, uint8_t debugger)
{
    (void)debugger;
    uint32_t size = round_bytes(bytes);
    uint8_t *limit = allocate_system_run(size, PAGE_READWRITE, KERNEL_STACK);
    return limit ? limit + size : NULL;
}

static void STDCALL delete_kernel_stack(void *stack_base, void *stack_limit)
{
    sched_preempt_disable();
    struct memory_run *run = find_run((uintptr_t)stack_limit);
    if (run && run->kind == KERNEL_STACK && run->base == (uintptr_t)stack_limit &&
        run->base + run->bytes == (uintptr_t)stack_base) {
        release_run(run);
    }
    sched_preempt_enable();
}

static uint32_t STDCALL free_system(void *address, uint32_t bytes)
{
    uint32_t base = (uintptr_t)address;
    if (!mm_system_address(base) || (base & PAGE_MASK)) {
        return 0;
    }
    sched_preempt_disable();
    struct memory_run *run = find_run(base);
    uint32_t released = 0;
    if (!run || run->kind != SYSTEM || (!bytes && base != run->base)) {
        goto out;
    }
    uint32_t offset = base - run->base;
    uint32_t size = bytes ? round_bytes(bytes) : run->bytes;
    if (!size || size > run->bytes - offset) {
        goto out;
    }
    uint32_t tail = run->bytes - offset - size;
    if (offset && tail) {
        struct memory_run *suffix = free_slot();
        if (!suffix) {
            goto out;
        }
        *suffix = (struct memory_run){base + size, tail, run->initial_protect, SYSTEM,
                                      run->caller};
    }
    if (offset) {
        run->bytes = offset;
    } else if (tail) {
        run->base += size;
        run->bytes = tail;
    } else {
        *run = (struct memory_run){0};
    }
    release_pages(base, size, SYSTEM);
    released = size / MM_PAGE_SIZE;
out:
    sched_preempt_enable();
    return released;
}

/* New anonymous virtual allocations start on a 64 KiB allocation boundary.
 * Committing pages within an existing reservation remains page-granular. */
#define VIRTUAL_GRANULARITY (64u * 1024u)

static uint32_t reserve_virtual_range(uint32_t bytes, uint32_t high, uint32_t base)
{
    uint32_t last = high < MM_RESERVE_LIMIT ? high : MM_RESERVE_LIMIT - 1;
    while (base <= last && bytes - 1 <= last - base) {
        /* Runs are usually created in address order. Keep walking after
         * a collision instead of rescanning the prefix for every run.
         * Reused slots can be out of order, so verify a moved candidate
         * against the whole table before accepting it. */
        uint32_t candidate = base;
        struct memory_run_cursor cursor = { .block = &run_table };
        const struct memory_run *run;
        while ((run = next_run(&cursor))) {
            if (mm_reserve_address(run->base) &&
                run->base < base + bytes && run->base + run->bytes > base) {
                base = (run->base + run->bytes + VIRTUAL_GRANULARITY - 1) &
                       ~(VIRTUAL_GRANULARITY - 1);
                if (base > last || bytes - 1 > last - base) {
                    return 0;
                }
            }
        }
        if (base == candidate) {
            return base;
        }
    }
    return 0;
}

static bool commit_reserved_range(uint32_t base, uint32_t bytes)
{
    if (bytes / MM_PAGE_SIZE > mm_free_page_count()) {
        kheap_trim();
    }
    for (uint32_t off = 0; off < bytes; off += MM_PAGE_SIZE) {
        uint32_t address = base + off;
        if (!mm_lookup_physical(address) && !mm_zero_protection(address) &&
            !mm_back_reserve_page(address)) {
            /* Previously committed pages already have protection recorded.
             * Roll back the new backing while leaving the reservation intact. */
            for (uint32_t i = 0; i < off; i += MM_PAGE_SIZE) {
                if (!page_protection(base + i)) {
                    mm_unback_reserve_page(base + i);
                }
            }
            return false;
        }
    }
    return true;
}

static uint32_t STDCALL allocate_virtual_inner(void **address, uint32_t zero_bits,
                                         uint32_t *size, uint32_t type,
                                         uint32_t protect)
{
    if (!address || !size || zero_bits >= 32 || !valid_protect(protect)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!(type & (MEM_RESERVE | MEM_COMMIT)) ||
        (type & ~(MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN | MEM_NOZERO))) {
        return STATUS_NOT_SUPPORTED;
    }
    uint32_t start = (uintptr_t)*address;
    uint32_t offset = start & PAGE_MASK;
    if (*size > UINT32_MAX - offset) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t length = *size + offset;
    uint32_t bytes = length <= UINT32_MAX - PAGE_MASK ?
                     (length + PAGE_MASK) & ~PAGE_MASK : 0;
    if ((type & MEM_COMMIT) && bytes > MM_MAX_RAM_BYTES) {
        return STATUS_NO_MEMORY;
    }
    uint32_t base = start & ~PAGE_MASK;
    uint32_t high = UINT32_MAX >> zero_bits;
    if (!*size || !bytes || base > high || bytes - 1 > high - base) {
        return STATUS_INVALID_PARAMETER;
    }

    sched_preempt_disable();
    uint32_t result = STATUS_NO_MEMORY;
    struct memory_run *run = base ? find_run(base) : NULL;
    if (run) {
        if (run->kind != VIRTUAL || (type & MEM_RESERVE) ||
            bytes > run->bytes - (base - run->base)) {
            result = STATUS_CONFLICTING_ADDRESSES;
        } else if (!mm_reserve_address(base) || commit_reserved_range(base, bytes)) {
            set_pages(base, bytes, protect, !mm_reserve_address(base));
            result = 0;
        }
    } else if (base && !(type & MEM_RESERVE)) {
        result = STATUS_CONFLICTING_ADDRESSES;
    } else if ((run = free_slot())) {
        /* Anonymous virtual memory can use movable frames at any size.
         * Keep physically contiguous memory for callers that request it. */
        bool commit = (type & MEM_COMMIT) != 0;
        uint32_t reserved_base = !base ?
                                 reserve_virtual_range(bytes, high, MM_RESERVE_BASE) : 0;
        if (base && mm_reserve_address(base) &&
            bytes <= MM_RESERVE_LIMIT - base) {
            reserved_base = reserve_virtual_range(bytes, base + bytes - 1, base);
        }
        if (reserved_base && (!commit || commit_reserved_range(reserved_base, bytes))) {
            base = reserved_base;
            if (commit) {
                set_pages(base, bytes, protect, false);
            }
            *run = (struct memory_run){base, bytes, protect, VIRTUAL,
                                       xbox_trace_current_caller()};
            result = 0;
        } else {
            void *allocated = base ? mm_alloc_pages_at(base, bytes / MM_PAGE_SIZE) :
                               mm_alloc_pages_between(bytes / MM_PAGE_SIZE, 0, high,
                                                      VIRTUAL_GRANULARITY);
            if (allocated) {
                base = (uintptr_t)allocated;
                *run = (struct memory_run){base, bytes, protect, VIRTUAL,
                                           xbox_trace_current_caller()};
                set_pages(base, bytes, type & MEM_COMMIT ? protect : 0, false);
                result = 0;
            } else if (base) {
                result = STATUS_CONFLICTING_ADDRESSES;
            }
        }
    }
    if (!result) {
        *address = (void *)(uintptr_t)base;
        *size = bytes;
    }
    sched_preempt_enable();
    return result;
}

static uint32_t STDCALL allocate_virtual(void **address, uint32_t zero_bits,
                                         uint32_t *size, uint32_t type,
                                         uint32_t protect)
{
    uint32_t want = size ? *size : 0, at = address ? (uint32_t)*address : 0;
    uint32_t status = allocate_virtual_inner(address, zero_bits, size, type,
                                             protect);
    if (!status) {
        journal(type & MEM_RESERVE ? "+reserve" : "+commit", VIRTUAL,
                (uint32_t)*address, *size, xbox_trace_current_caller());
    }
    if (status) {
        kprintf("  [kernel] NtAllocateVirtualMemory at %08x size %08x "
                "type %08x protect %08x failed: %08x (caller %08x), %u free "
                "pages\n", at, want, type, protect, status,
                (uint32_t)__builtin_return_address(0), mm_free_page_count());
    }
    return status;
}

static uint32_t STDCALL free_virtual_inner(void **address, uint32_t *size,
                                           uint32_t type)
{
    if (!address || !size || (type != MEM_RELEASE && type != MEM_DECOMMIT)) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t start = (uintptr_t)*address;
    uint32_t base = start & ~PAGE_MASK;
    sched_preempt_disable();
    struct memory_run *run = find_run(base);
    uint32_t result = STATUS_INVALID_PARAMETER;
    if (run && run->kind == VIRTUAL) {
        if (type == MEM_RELEASE && start == run->base && !*size) {
            *size = run->bytes;
            release_run(run);
            result = 0;
        } else if (type == MEM_DECOMMIT && *size <= UINT32_MAX - (start - base)) {
            uint32_t bytes = *size ? round_bytes(*size + start - base) :
                             start == run->base ? run->bytes : 0;
            if (bytes && bytes <= run->bytes - (base - run->base)) {
                set_pages(base, bytes, 0, false);
                *address = (void *)(uintptr_t)base;
                *size = bytes;
                result = 0;
            }
        }
    }
    sched_preempt_enable();
    return result;
}

static uint32_t STDCALL free_virtual(void **address, uint32_t *size, uint32_t type)
{
    uint32_t status = free_virtual_inner(address, size, type);
    if (!status) {
        journal(type == MEM_RELEASE ? "-release" : "-decommit", VIRTUAL,
                (uint32_t)*address, *size, xbox_trace_current_caller());
    }
    return status;
}

/* Page-aligned regions of the guest PE as reported by the memory APIs. */
static uint32_t kernel_region(uint32_t address, uint32_t *protect)
{
    uint32_t rva = (address & ~PAGE_MASK) - KERNEL_IMAGE_BASE;
    if (rva >= kernel_image.size) {
        return 0;
    }
    if (rva < MM_PAGE_SIZE) {
        *protect = PAGE_READONLY;
        return MM_PAGE_SIZE - rva;
    }
    if (rva < kernel_image.exports_rva) {
        *protect = PAGE_EXECUTE_READ;
        return kernel_image.exports_rva - rva;
    }
    if (rva < kernel_image.data_rva) {
        *protect = PAGE_READONLY;
        return kernel_image.data_rva - rva;
    }
    *protect = PAGE_READWRITE;
    return kernel_image.size - rva;
}

static uint32_t STDCALL query_virtual(const void *address, struct memory_information *out)
{
    if (!out) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t protect;
    uint32_t bytes = kernel_region((uintptr_t)address, &protect);
    if (bytes) {
        *out = (struct memory_information){
            (uintptr_t)address & ~PAGE_MASK, KERNEL_IMAGE_BASE, PAGE_READONLY,
            bytes, MEM_COMMIT, protect, MEM_IMAGE,
        };
        return 0;
    }
    uint32_t alias = (uintptr_t)address - run_address((uintptr_t)address);
    uint32_t base = run_address((uintptr_t)address) & ~PAGE_MASK;
    if (base >= MM_MAX_RAM_BYTES && !mm_system_address(base) &&
        !mm_reserve_address(base)) {
        return STATUS_INVALID_PARAMETER;
    }
    sched_preempt_disable();
    const struct memory_run *run = find_run(base);
    protect = run ? page_protection(run_mapping(run, base)) : 0;
    if (run) {
        do {
            bytes += MM_PAGE_SIZE;
        } while (base + bytes < run->base + run->bytes &&
                 page_protection(run_mapping(run, base + bytes)) == protect);
    } else if (mm_reserve_address(base)) {
        uint32_t next = MM_RESERVE_LIMIT;
        struct memory_run_cursor cursor = { .block = &run_table };
        for (const struct memory_run *r; (r = next_run(&cursor));) {
            if (r->base > base && r->base < next) {
                next = r->base;
            }
        }
        bytes = next - base;
    } else {
        bytes = mm_free_bytes_at(base);
        if (!bytes) {
            sched_preempt_enable();
            return STATUS_INVALID_PARAMETER;
        }
    }
    *out = (struct memory_information){
        base + alias, run ? run->base + alias : 0,
        run ? run->initial_protect : 0, bytes,
        run ? (protect ? MEM_COMMIT : MEM_RESERVE) : MEM_FREE,
        protect, run ? MEM_PRIVATE : 0,
    };
    sched_preempt_enable();
    return 0;
}

static uint32_t STDCALL query_protect(const void *address)
{
    uint32_t protect;
    if (kernel_region((uintptr_t)address, &protect)) {
        return protect;
    }
    uint32_t page = mm_lookup_physical((uintptr_t)address) / MM_PAGE_SIZE;
    return page < sizeof(mm_page_protect) / sizeof(mm_page_protect[0]) ?
           page_protection((uintptr_t)address) : 0;
}

static uint32_t STDCALL query_size(const void *address)
{
    sched_preempt_disable();
    const struct memory_run *run = find_run(run_address((uintptr_t)address));
    uint32_t size = run ? run->bytes : 0;
    uint32_t base = run ? run->base : 0;
    sched_preempt_enable();
    static unsigned logged;
    if (logged++ < 48) {
        kprintf("  [mem] MmQueryAllocationSize %08x -> %u (run %08x), caller %08x "
                "task %u\n", (uint32_t)(uintptr_t)address, size, base,
                xbox_trace_current_caller(), sched_current_id());
    }
    return size;
}

static uint32_t STDCALL protect_virtual(void **address, uint32_t *size,
                                        uint32_t protect, uint32_t *old)
{
    if (!address || !size || !old || !valid_protect(protect)) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t alias = (uintptr_t)*address - run_address((uintptr_t)*address);
    uint32_t start = (uintptr_t)*address - alias;
    uint32_t base = start & ~PAGE_MASK;
    if (!*size || *size > UINT32_MAX - (start - base)) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t bytes = round_bytes(*size + start - base);
    sched_preempt_disable();
    uint32_t result = STATUS_CONFLICTING_ADDRESSES;
    const struct memory_run *run = find_run(base);
    if (run && bytes && bytes <= run->bytes - (base - run->base)) {
        uint32_t offset = 0;
        while (offset < bytes && page_protection(run_mapping(run, base + offset))) {
            offset += MM_PAGE_SIZE;
        }
        result = STATUS_NOT_COMMITTED;
        if (offset == bytes) {
            uint32_t mapping = run_mapping(run, base);
            *old = page_protection(mapping);
            set_pages(mapping, bytes, protect, false);
            *address = (void *)(uintptr_t)(base + alias);
            *size = bytes;
            result = 0;
        }
    }
    sched_preempt_enable();
    return result;
}

static void STDCALL set_protect(void *address, uint32_t bytes, uint32_t protect)
{
    uint32_t old;
    protect_virtual(&address, &bytes, protect, &old);
}

void xbox_memory_describe(uint32_t address)
{
    uint32_t base = run_address(address);
    const struct memory_run *run = find_run(base & ~PAGE_MASK);
    static const char *const *const kinds = kind_names;
    if (run) {
        kprintf("  [kernel] %08x is in a %s run %08x+%08x (initial protect "
                "%08x), page protect %08x\n", address, kinds[run->kind],
                run->base, run->bytes, run->initial_protect,
                page_protection(run_mapping(run, base)));
    } else {
        kprintf("  [kernel] %08x is not in any title allocation (%u free "
                "bytes from there)\n", address, mm_free_bytes_at(base & ~PAGE_MASK));
    }
    const struct memory_run *below = NULL;
    struct memory_run_cursor cursor = { .block = &run_table };
    for (const struct memory_run *r; (r = next_run(&cursor));) {
        if (r->base && r->base + r->bytes <= (base & ~PAGE_MASK) &&
            (!below || r->base > below->base)) {
            below = r;
        }
    }
    if (below) {
        kprintf("  [kernel] nearest run below: %s %08x+%08x\n",
                kinds[below->kind], below->base, below->bytes);
    }
}

static bool committed_range(uint32_t address, uint32_t bytes)
{
    for (uint32_t a = address & ~PAGE_MASK; a < address + bytes; a += MM_PAGE_SIZE) {
        if (!find_run(a) || !page_protection(a)) {
            return false;
        }
    }
    return true;
}

/* A title heap segment's blocks, for a crash report: 16-byte block headers
 * whose first half-word is the block size in 16-byte units, with flags in
 * byte 5 (busy 0x01, last in its range 0x10), as the title's own heap
 * writes them (observed: a 2048-byte block is 0x81 units, its data 16
 * bytes after the header). Title data, never code. */
static void walk_heap_segment(uint32_t segment)
{
    const uint32_t *h = (const uint32_t *)(uintptr_t)segment;
    uint32_t entry = h[0x28 / 4], end = h[0x2c / 4];
    kprintf("  [heap] segment %08x: heap %08x, pages %u, first %08x, end %08x, "
            "uncommitted %u pages in %u ranges (largest %u KiB)\n", segment,
            h[0x18 / 4], h[0x24 / 4], entry, end, h[0x30 / 4], h[0x34 / 4],
            h[0x1c / 4] >> 10);
    uint32_t busy = 0, busy_bytes = 0, free = 0, free_bytes = 0, largest_free = 0;
    unsigned listed = 0, walked = 0;
    while (entry >= segment && entry < end && walked < 20000 &&
           committed_range(entry, 8)) {
        const uint8_t *e = (const uint8_t *)(uintptr_t)entry;
        uint32_t bytes = (uint32_t)(e[0] | e[1] << 8) * 16;
        uint8_t flags = e[5];
        if (!bytes) {
            kprintf("  [heap]   stop at %08x: zero size\n", entry);
            break;
        }
        walked++;
        if (flags & 1) {
            busy++;
            busy_bytes += bytes;
        } else {
            free++;
            free_bytes += bytes;
            largest_free = bytes > largest_free ? bytes : largest_free;
        }
        if (bytes >= (8u << 10) && listed < 60) {
            listed++;
            kprintf("  [heap]   %08x %6u KiB %s flags %02x\n", entry, bytes >> 10,
                    flags & 1 ? "busy" : "free", flags);
        }
        if (flags & 0x10) {
            kprintf("  [heap]   last entry of a range at %08x (end %08x)\n",
                    entry, entry + bytes);
            break;
        }
        entry += bytes;
    }
    kprintf("  [heap]   %u busy (%u KiB), %u free (%u KiB, largest %u KiB), "
            "%u walked\n", busy, busy_bytes >> 10, free, free_bytes >> 10,
            largest_free >> 10, walked);
}

/* A title heap's header and segments, found by their signatures. */
static void report_title_heaps(const struct memory_run *large, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        if (large[i].kind != VIRTUAL || !committed_range(large[i].base, 0x400)) {
            continue;
        }
        const uint32_t *w = (const uint32_t *)(uintptr_t)large[i].base;
        if (w[4] == 0xeeffeeffu) {
            kprintf("  [heap] heap header at %08x:\n", large[i].base);
            for (unsigned row = 0; row < 0x320 / 4; row += 8) {
                kprintf("  [heap]   +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                        row * 4, w[row], w[row + 1], w[row + 2], w[row + 3],
                        w[row + 4], w[row + 5], w[row + 6], w[row + 7]);
            }
            /* Its first segment follows the header. */
            for (unsigned off = 0x18; off < 0x1000 - 0x40; off += 8) {
                if (w[off / 4 + 4] == 0xffeeffeeu) {
                    walk_heap_segment(large[i].base + off);
                    break;
                }
            }
        } else if (w[4] == 0xffeeffeeu) {
            walk_heap_segment(large[i].base);
        }
    }
}

/* The title's allocations at a crash: totals, the call sites holding the
 * most memory and the large blocks, so a full pool can be traced to what
 * filled it. */
void xbox_memory_report(void)
{
    struct group { uint32_t caller, count, bytes; enum memory_kind kind; };
    static struct group groups[48] FW_PRIVATE_BSS;
    static struct memory_run large[32] FW_PRIVATE_BSS;
    unsigned group_count = 0, large_count = 0, runs_used = 0;
    uint32_t other_count = 0, other_bytes = 0;
    uint32_t count[KERNEL_STACK + 1] = {0}, bytes[KERNEL_STACK + 1] = {0}, committed = 0;

    sched_preempt_disable();
    struct memory_run_cursor cursor = { .block = &run_table };
    for (const struct memory_run *run; (run = next_run(&cursor));) {
        if (!run->base) {
            continue;
        }
        runs_used++;
        count[run->kind]++;
        bytes[run->kind] += run->bytes;
        if (run->kind == VIRTUAL) {
            for (uint32_t off = 0; off < run->bytes; off += MM_PAGE_SIZE) {
                committed += page_protection(run->base + off) ? MM_PAGE_SIZE : 0;
            }
        }
        unsigned g = 0;
        while (g < group_count &&
               (groups[g].caller != run->caller || groups[g].kind != run->kind)) {
            g++;
        }
        if (g == group_count && group_count < sizeof(groups) / sizeof(groups[0])) {
            groups[group_count++] = (struct group){run->caller, 0, 0, run->kind};
        }
        if (g < group_count) {
            groups[g].count++;
            groups[g].bytes += run->bytes;
        } else {
            other_count++;
            other_bytes += run->bytes;
        }
        if (run->bytes >= (512u << 10) && large_count < sizeof(large) / sizeof(large[0])) {
            large[large_count++] = *run;
        }
    }
    sched_preempt_enable();

    kprintf("  [mem] title memory: %u runs; virtual %u (%u KiB, %u KiB committed), "
            "contiguous %u (%u KiB), system %u (%u KiB); %u pages free, longest "
            "free run %u pages\n", runs_used, count[VIRTUAL], bytes[VIRTUAL] >> 10,
            committed >> 10, count[CONTIGUOUS], bytes[CONTIGUOUS] >> 10,
            count[SYSTEM] + count[KERNEL_STACK], (bytes[SYSTEM] + bytes[KERNEL_STACK]) >> 10, mm_free_page_count(),
            mm_largest_free_run());
    /* Largest holders first. */
    for (unsigned i = 0; i < group_count; i++) {
        for (unsigned j = i + 1; j < group_count; j++) {
            if (groups[j].bytes > groups[i].bytes) {
                struct group t = groups[i];
                groups[i] = groups[j];
                groups[j] = t;
            }
        }
    }
    for (unsigned i = 0; i < group_count && i < 32; i++) {
        kprintf("  [mem]   caller %08x %s: %u runs, %u KiB\n", groups[i].caller,
                kind_names[groups[i].kind], groups[i].count, groups[i].bytes >> 10);
    }
    if (other_count) {
        kprintf("  [mem]   other call sites: %u runs, %u KiB\n", other_count,
                other_bytes >> 10);
    }
    report_title_heaps(large, large_count);
    for (unsigned i = 0; i < large_count; i++) {
        kprintf("  [mem]   block %08x+%08x %s protect %08x, caller %08x",
                large[i].base, large[i].bytes, kind_names[large[i].kind],
                large[i].initial_protect, large[i].caller);
        if (large[i].kind == VIRTUAL) {
            /* Committed pages and ranges: a heap at the end of its reserve
             * has no room to grow. */
            uint32_t committed_here = 0, ranges = 0, top = 0;
            bool in_range = false;
            for (uint32_t off = 0; off < large[i].bytes; off += MM_PAGE_SIZE) {
                bool on = *protection_at(large[i].base + off) != 0;
                if (on) {
                    committed_here += MM_PAGE_SIZE;
                    top = large[i].base + off + MM_PAGE_SIZE;
                    ranges += !in_range;
                }
                in_range = on;
            }
            kprintf(", %u KiB committed in %u ranges, top %08x", committed_here >> 10,
                    ranges, top);
        }
        kprintf("\n");
        /* The first words of a title heap region: its own header (data,
         * never code), to read how much free space the heap believes it
         * has and whether it may grow. */
        if (large[i].kind == VIRTUAL && page_protection(large[i].base) &&
            mm_ram_range_present(large[i].base, 64)) {
            const uint32_t *w = (const uint32_t *)(uintptr_t)large[i].base;
            for (unsigned row = 0; row < 16; row += 8) {
                kprintf("  [mem]     +%02x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                        row * 4, w[row], w[row + 1], w[row + 2], w[row + 3],
                        w[row + 4], w[row + 5], w[row + 6], w[row + 7]);
            }
        }
    }
}

bool xbox_memory_is_launch_page(uint32_t address)
{
    uint32_t base = mm_physical(address);
    const struct memory_run *run = find_run(base);
    return run && run->kind == CONTIGUOUS && run->base == base &&
           run->bytes == MM_PAGE_SIZE && mm_ram_range_writable(address, MM_PAGE_SIZE);
}

uint32_t xbox_memory_scanout_allocation(uint32_t physical)
{
    const struct memory_run *run = find_run(physical);
    return run && run->kind == CONTIGUOUS ? run->base : 0;
}

void xbox_memory_finish(uint32_t retained_page, uint32_t scanout_base)
{
    uint32_t retained_base = mm_physical(retained_page);
    contiguous_failures[0] = contiguous_failures[1] = 0;
    struct memory_run_block *previous = NULL;
    for (struct memory_run_block *block = &run_table; block;) {
        struct memory_run_block *next = block->next;
        bool retained = false;
        for (unsigned i = 0; i < block->count; i++) {
            struct memory_run *run = &block->slots[i];
            if (!run->base) {
                continue;
            }
            if (run->base == retained_base || run->base == scanout_base) {
                retained = true;
            } else {
                release_run(run);
            }
        }
        if (previous && !retained) {
            previous->next = next;
            mm_free_system_pages((uintptr_t)block, 1);
        } else {
            previous = block;
        }
        block = next;
    }
}

uint32_t xbox_memory_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 166: return (uintptr_t)allocate_contiguous_ex;
    case 167: return (uintptr_t)allocate_system;
    case 169: return (uintptr_t)create_kernel_stack;
    case 170: return (uintptr_t)delete_kernel_stack;
    case 172: return (uintptr_t)free_system;
    case 179: return (uintptr_t)query_protect;
    case 180: return (uintptr_t)query_size;
    case 182: return (uintptr_t)set_protect;
    case 184: return (uintptr_t)allocate_virtual;
    case 199: return (uintptr_t)free_virtual;
    case 204: return (uintptr_t)protect_virtual;
    case 217: return (uintptr_t)query_virtual;
    default: return 0;
    }
}
