/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Wait probe: what memory a stuck title thread polls, and who writes it.
 *
 * This works from CPU behaviour only and never reads or decodes title
 * instructions:
 *
 * 1. When the activity report finds one title thread spinning in one
 *    place, the next timer tick on that thread hides the title's data
 *    pages (clears their present bits) and single-steps the thread for a
 *    while with interrupts off. Each page fault gives the data address the
 *    thread touched (CR2) and whether it was a write (error code bit 1);
 *    the page is made present for that one instruction and hidden again
 *    at the next single-step trap. Instruction fetches from a hidden page
 *    just make the page present for good.
 * 2. The most-read addresses get debug-register write watchpoints
 *    (Intel SDM Vol. 3, "Debug Registers"). Every CPU write records the
 *    writer's address (the instruction after the write), task and the
 *    value. The timer also compares the values each tick, so a change
 *    with no CPU write (GPU or DMA) shows too.
 */
#include <stdbool.h>
#include <stddef.h>
#include "console.h"
#include "cpu.h"
#include "idt.h"
#include "mm.h"
#include "sched.h"
#include "timer.h"
#include "wait-probe.h"
#include "xbox-kernel.h"
#include "xbox-memory.h"

#define FRAMES (MM_MAX_RAM_BYTES / MM_PAGE_SIZE)
#define MAX_DATA_RANGES 32
#define MAX_RECORDS 48
#define MAX_PENDING 4
#define STEP_LIMIT 40000u
#define FAULT_LIMIT 4000u
#define PROBE_MS 200u
#define WATCHES 4
#define WRITERS 16
#define HOT_WRITES 20000u    /* then the watchpoint is turned off */

#define EFLAGS_TF (1u << 8)
#define EFLAGS_IF (1u << 9)
#define DR6_BS (1u << 14)
#define PF_WRITE (1u << 1)

enum probe_state { IDLE, ARMED, RUNNING, DONE };

/* Pages hidden by the probe, by page index: bit 0 the identity address
 * index * 4 KiB, bit 1 the RAM alias address MM_RAM_ALIAS + index * 4 KiB. */
static uint8_t hidden[FRAMES] FW_PRIVATE_BSS;
static struct { uint32_t start, end; } data_ranges[MAX_DATA_RANGES];
static unsigned data_range_count;

static struct {
    enum probe_state state;
    unsigned task;
    uint32_t hot, esp, regs[8];
    uint32_t started, steps, faults, other_faults, fetches, hidden_pages;
    uint32_t saved_if;
    bool fix_frame;                 /* the thread's frame still has TF set */
    const char *end_reason;
    uint32_t pending[MAX_PENDING];
    unsigned pending_count;
} probe;

static struct record {
    uint32_t eip, address, count;
    bool write;
} records[MAX_RECORDS];
static unsigned record_count, records_dropped;

static struct watch {
    uint32_t address, reads, value, armed_at;
    uint32_t writes, silent_changes, last_change;
    struct writer { uint32_t eip, count, last_tick, value; unsigned task; } writers[WRITERS];
    struct writer last;
    bool disabled;
} watches[WATCHES];
static uint32_t dr7_value;
static bool news_printed;
static unsigned watch_count;

static inline uint32_t read_dr6(void)
{
    uint32_t v;
    __asm__ volatile("mov %%dr6, %0" : "=r"(v));
    return v;
}

static inline void write_dr6(uint32_t v)
{
    __asm__ volatile("mov %0, %%dr6" : : "r"(v));
}

static inline void write_dr7(uint32_t v)
{
    __asm__ volatile("mov %0, %%dr7" : : "r"(v) : "memory");
}

static void write_dr(unsigned i, uint32_t v)
{
    switch (i) {
    case 0: __asm__ volatile("mov %0, %%dr0" : : "r"(v)); break;
    case 1: __asm__ volatile("mov %0, %%dr1" : : "r"(v)); break;
    case 2: __asm__ volatile("mov %0, %%dr2" : : "r"(v)); break;
    default: __asm__ volatile("mov %0, %%dr3" : : "r"(v)); break;
    }
}

static uint32_t va_of(uint32_t index, unsigned bit)
{
    return (bit == 1 ? 0 : MM_RAM_ALIAS) + index * MM_PAGE_SIZE;
}

/* Page index and mapping bit of a virtual address; false if neither. */
static bool index_of(uint32_t va, uint32_t *index, unsigned *bit)
{
    if (va / MM_PAGE_SIZE < FRAMES) {
        *index = va / MM_PAGE_SIZE;
        *bit = 1;
        return true;
    }
    if (va >= MM_RAM_ALIAS && (va - MM_RAM_ALIAS) / MM_PAGE_SIZE < FRAMES) {
        *index = (va - MM_RAM_ALIAS) / MM_PAGE_SIZE;
        *bit = 2;
        return true;
    }
    return false;
}

static void set_hidden(uint32_t index, unsigned bit, bool hide)
{
    uint32_t frame;
    if (hide && !(hidden[index] & bit)) {
        if (mm_probe_set_va(va_of(index, bit), true, &frame)) {
            hidden[index] |= (uint8_t)bit;
            probe.hidden_pages++;
        }
    } else if (!hide && (hidden[index] & bit)) {
        mm_probe_set_va(va_of(index, bit), false, &frame);
    }
}

static void restore_all(void)
{
    for (uint32_t i = 0; i < FRAMES; i++) {
        if (hidden[i]) {
            set_hidden(i, 1, false);
            set_hidden(i, 2, false);
            hidden[i] = 0;
        }
    }
}

void wait_probe_title_reset(void)
{
    uint32_t flags = cpu_irq_save();
    write_dr7(0);
    dr7_value = 0;
    if (probe.state == RUNNING) {
        restore_all();
    }
    probe = (__typeof__(probe)){0};
    record_count = records_dropped = watch_count = 0;
    news_printed = false;
    data_range_count = 0;
    cpu_irq_restore(flags);
}

void wait_probe_add_data(uint32_t address, uint32_t size)
{
    if (data_range_count < MAX_DATA_RANGES && size) {
        data_ranges[data_range_count].start = address;
        data_ranges[data_range_count].end = address + size;
        data_range_count++;
    }
}

void wait_probe_request(unsigned task, uint32_t eip, uint32_t esp,
                        const uint32_t regs[8])
{
    uint32_t flags = cpu_irq_save();
    if (probe.state == IDLE && task) {
        probe.state = ARMED;
        probe.task = task;
        probe.hot = eip;
        probe.esp = esp;
        for (unsigned i = 0; i < 8; i++) {
            probe.regs[i] = regs[i];
        }
    }
    cpu_irq_restore(flags);
}

static uint32_t stack_frames[5];

static bool near_stack(uint32_t frame)
{
    for (unsigned i = 0; i < 5; i++) {
        if (stack_frames[i] == frame) {
            return true;
        }
    }
    return false;
}

static uint32_t frame_of(uint32_t va)
{
    uint32_t phys = mm_physical(va);
    return phys ? phys / MM_PAGE_SIZE : UINT32_MAX;
}

/* May this page be hidden? Never firmware memory, page tables, title
 * code or the stuck thread's stack (the fault frames go there). */
static bool hideable(uint32_t va, uint32_t frame, bool any_owner)
{
    if (frame == UINT32_MAX || mm_firmware_frame(frame) || near_stack(frame) ||
        xbox_in_title_code(va & ~(MM_PAGE_SIZE - 1), MM_PAGE_SIZE)) {
        return false;
    }
    if (any_owner) {
        return !mm_is_paging_frame(frame);
    }
    if (xbox_memory_title_frame(frame)) {
        return true;
    }
    uint32_t start = va & ~(MM_PAGE_SIZE - 1);
    for (unsigned i = 0; i < data_range_count; i++) {
        if (start < data_ranges[i].end && start + MM_PAGE_SIZE > data_ranges[i].start) {
            return true;
        }
    }
    return false;
}

/* In the thread's timer tick: hide the data pages and start stepping. */
static void start(struct isr_frame *f)
{
    for (int k = -2; k <= 2; k++) {
        stack_frames[k + 2] = frame_of(probe.esp + (uint32_t)(k * (int)MM_PAGE_SIZE));
    }
    uint32_t pages = mm_ram_bytes() / MM_PAGE_SIZE;
    if (pages > FRAMES) {
        pages = FRAMES;
    }
    for (uint32_t i = 1; i < pages; i++) {
        for (unsigned bit = 1; bit <= 2; bit <<= 1) {
            uint32_t va = va_of(i, bit);
            if (hideable(va, frame_of(va), false)) {
                set_hidden(i, bit, true);
            }
        }
    }
    /* Pages the stuck registers point at, wherever they are. */
    for (unsigned r = 0; r < 8; r++) {
        for (uint32_t va = probe.regs[r] & ~(MM_PAGE_SIZE - 1);
             va <= probe.regs[r] + 64; va += MM_PAGE_SIZE) {
            uint32_t index;
            unsigned bit;
            if (va >= 0x10000u && index_of(va, &index, &bit) &&
                hideable(va, frame_of(va), true)) {
                set_hidden(index, bit, true);
            }
        }
    }
    probe.state = RUNNING;
    probe.started = timer_ticks();
    probe.saved_if = f->eflags & EFLAGS_IF;
    probe.fix_frame = true;
    f->eflags = (f->eflags | EFLAGS_TF) & ~EFLAGS_IF;
    sched_preempt_disable();
}

static void arm_watches(void)
{
    /* Most-read addresses, as aligned dwords. Reads made near the spin
     * site rank first. */
    bool used[MAX_RECORDS] = {0};
    uint32_t dr7 = 0;
    watch_count = 0;
    while (watch_count < WATCHES) {
        int best = -1;
        uint64_t best_score = 0;
        for (unsigned i = 0; i < record_count; i++) {
            const struct record *r = &records[i];
            if (used[i] || r->write) {
                continue;
            }
            bool near = r->eip - probe.hot + 512u < 1024u;
            uint64_t score = (uint64_t)r->count + (near ? 1ull << 32 : 0);
            if (score > best_score) {
                best_score = score;
                best = (int)i;
            }
        }
        if (best < 0) {
            break;
        }
        used[best] = true;
        uint32_t address = records[best].address & ~3u;
        bool duplicate = false;
        for (unsigned w = 0; w < watch_count; w++) {
            duplicate |= watches[w].address == address;
        }
        if (duplicate || !mm_ram_range_present(address, 4)) {
            continue;
        }
        struct watch *w = &watches[watch_count];
        *w = (struct watch){
            .address = address, .reads = records[best].count,
            .value = *(volatile uint32_t *)(uintptr_t)address,
            .armed_at = timer_ticks(),
        };
        write_dr(watch_count, address);
        /* Local and global enable, break on data writes, 4 bytes. */
        dr7 |= 3u << (watch_count * 2);
        dr7 |= (1u | 3u << 2) << (16 + watch_count * 4);
        watch_count++;
    }
    write_dr6(0);
    dr7_value = dr7;
    write_dr7(dr7);
}

/* Restore every hidden page and stop stepping. */
static void finish(struct isr_frame *f, const char *reason)
{
    restore_all();
    probe.pending_count = 0;
    probe.state = DONE;
    probe.end_reason = reason;
    if (f) {
        f->eflags = (f->eflags & ~(EFLAGS_TF | EFLAGS_IF)) | probe.saved_if;
        probe.fix_frame = false;
    }
    sched_preempt_enable();
    arm_watches();
}

static void record(uint32_t eip, uint32_t address, bool write)
{
    for (unsigned i = 0; i < record_count; i++) {
        struct record *r = &records[i];
        if (r->eip == eip && r->address == address && r->write == write) {
            r->count++;
            return;
        }
    }
    if (record_count < MAX_RECORDS) {
        records[record_count++] = (struct record){eip, address, 1, write};
    } else {
        records_dropped++;
    }
}

static bool page_fault(struct isr_frame *f)
{
    uint32_t cr2 = read_cr2();
    uint32_t index;
    unsigned bit;
    if (probe.state != RUNNING || !index_of(cr2, &index, &bit) ||
        !(hidden[index] & bit)) {
        if (probe.state == RUNNING) {
            finish(sched_current_id() == probe.task ? f : NULL,
                   "a fault outside the hidden pages");
        }
        return false;
    }
    set_hidden(index, bit, false);
    bool fetch = cr2 / MM_PAGE_SIZE == f->eip / MM_PAGE_SIZE ||
                 cr2 / MM_PAGE_SIZE == (f->eip + 15) / MM_PAGE_SIZE;
    if (fetch || probe.pending_count == MAX_PENDING) {
        hidden[index] &= (uint8_t)~bit;     /* code, or no room: keep it */
        probe.fetches += fetch;
    } else {
        probe.pending[probe.pending_count++] = index * 4 + bit;
    }
    if (sched_current_id() == probe.task && !fetch) {
        record(f->eip, cr2, (f->error_code & PF_WRITE) != 0);
        probe.faults++;
    } else if (!fetch) {
        probe.other_faults++;
    }
    return true;
}

static void watch_hit(struct isr_frame *f, unsigned i)
{
    struct watch *w = &watches[i];
    if (!mm_ram_range_present(w->address, 4)) {
        return;
    }
    uint32_t value = *(volatile uint32_t *)(uintptr_t)w->address;
    unsigned task = sched_current_id();
    w->writes++;
    if (w->writes >= HOT_WRITES && !w->disabled) {
        /* Written all the time: not what the thread waits for, and each
         * trap slows the title. Keep the counts, stop trapping. */
        w->disabled = true;
        dr7_value &= ~(3u << (i * 2));
        write_dr7(dr7_value);
    }
    if (value != w->value) {
        w->last_change = timer_ticks();
    }
    w->value = value;
    w->last = (struct writer){f->eip, 1, timer_ticks(), value, task};
    struct writer *slot = NULL;
    for (unsigned k = 0; k < WRITERS; k++) {
        struct writer *x = &w->writers[k];
        if (x->count && x->eip == f->eip && x->task == task) {
            slot = x;
            break;
        }
        if (!slot && !x->count) {
            slot = x;
        }
    }
    if (slot) {
        slot->count++;
        slot->eip = f->eip;
        slot->task = task;
        slot->last_tick = timer_ticks();
        slot->value = value;
    }
}

static bool debug_trap(struct isr_frame *f)
{
    uint32_t dr6 = read_dr6();
    bool handled = false;
    for (unsigned i = 0; i < watch_count; i++) {
        if (dr6 & (1u << i)) {
            watch_hit(f, i);
            handled = true;
        }
    }
    if (dr6 & DR6_BS) {
        handled = true;
        if (probe.state == RUNNING && sched_current_id() == probe.task) {
            for (unsigned i = 0; i < probe.pending_count; i++) {
                uint32_t index = probe.pending[i] / 4;
                unsigned bit = probe.pending[i] % 4;
                uint32_t frame;
                mm_probe_set_va(va_of(index, bit), true, &frame);
            }
            probe.pending_count = 0;
            probe.steps++;
            if (probe.steps >= STEP_LIMIT) {
                finish(f, "the step limit");
            } else if (probe.faults >= FAULT_LIMIT) {
                finish(f, "the fault limit");
            }
        } else if (probe.fix_frame && sched_current_id() == probe.task) {
            f->eflags = (f->eflags & ~(EFLAGS_TF | EFLAGS_IF)) | probe.saved_if;
            probe.fix_frame = false;
        } else {
            f->eflags &= ~EFLAGS_TF;
        }
    }
    write_dr6(0);
    return handled;
}

bool wait_probe_exception(struct isr_frame *f)
{
    if (f->vector == 14) {
        return page_fault(f);
    }
    if (f->vector == 1) {
        return debug_trap(f);
    }
    return false;
}

void wait_probe_tick(struct isr_frame *f)
{
    if (probe.state == ARMED && sched_current_id() == probe.task &&
        f->eip - probe.hot + 512u < 1024u) {
        start(f);
        return;
    }
    if (probe.state == RUNNING &&
        timer_ticks() - probe.started >= PROBE_MS) {
        /* The thread blocked or was switched out mid-probe. */
        finish(sched_current_id() == probe.task ? f : NULL, "the time limit");
    }
    for (unsigned i = 0; i < watch_count; i++) {
        struct watch *w = &watches[i];
        if (!mm_ram_range_present(w->address, 4)) {
            continue;
        }
        uint32_t value = *(volatile uint32_t *)(uintptr_t)w->address;
        if (value != w->value) {
            /* Changed without a debug trap: the GPU, DMA, or a write
             * the trap has not been taken for yet. */
            w->silent_changes += !w->disabled;
            w->value = value;
            w->last_change = timer_ticks();
        }
    }
}

static const char *where(uint32_t eip)
{
    return xbox_in_title_code(eip, 1) ? "title code" :
           eip >= 0xFF000000u ? "firmware" : "other";
}

bool wait_probe_has_news(void)
{
    return probe.state == DONE && !news_printed;
}

void wait_probe_report(void)
{
    uint32_t flags = cpu_irq_save();
    enum probe_state state = probe.state;
    cpu_irq_restore(flags);
    if (state == IDLE) {
        return;
    }
    uint32_t now = timer_ticks();
    if (state != DONE) {
        kprintf("  [probe] task %u at %08x: %s\n", probe.task, probe.hot,
                state == ARMED ? "waiting for a tick in the spin" : "running");
        return;
    }
    if (!news_printed) {
        news_printed = true;
        kprintf("  [probe] task %u spinning at %08x: %u steps, %u pages hidden, "
                "%u data faults (%u by other tasks, %u code pages), ended by %s\n",
                probe.task, probe.hot, probe.steps, probe.hidden_pages,
                probe.faults, probe.other_faults, probe.fetches,
                probe.end_reason ? probe.end_reason : "?");
        for (unsigned i = 0; i < record_count; i++) {
            const struct record *r = &records[i];
            kprintf("  [probe]   %s %08x x%u by eip %08x (%s)\n",
                    r->write ? "write" : "read ", r->address, r->count, r->eip,
                    where(r->eip));
        }
        if (records_dropped) {
            kprintf("  [probe]   %u more accesses not listed\n", records_dropped);
        }
        if (!record_count) {
            kprintf("  [probe]   no access to hidden pages: the loop reads only "
                    "registers, its stack, firmware memory or unhidden pages\n");
        }
    }
    for (unsigned i = 0; i < watch_count; i++) {
        flags = cpu_irq_save();
        struct watch w = watches[i];
        cpu_irq_restore(flags);
        kprintf("  [probe] watch %08x (read x%u in the spin): value %08x, "
                "%u CPU writes and %u changes without one in %u ms",
                w.address, w.reads, w.value, w.writes, w.silent_changes,
                now - w.armed_at);
        if (w.disabled) {
            kprintf(" (trapping stopped after %u writes)", HOT_WRITES);
        }
        if (w.last_change) {
            kprintf(", last change %u ms ago\n", now - w.last_change);
        } else {
            kprintf(", never changed\n");
        }
        if (w.writes) {
            kprintf("  [probe]   last writer: task %u, after eip %08x (%s), "
                    "%u ms ago, wrote %08x\n", w.last.task, w.last.eip,
                    where(w.last.eip), now - w.last.last_tick, w.last.value);
            for (unsigned k = 0; k < WRITERS; k++) {
                const struct writer *x = &w.writers[k];
                if (x->count) {
                    kprintf("  [probe]   writer task %u after eip %08x (%s) x%u, "
                            "last %u ms ago, wrote %08x\n", x->task, x->eip,
                            where(x->eip), x->count, now - x->last_tick, x->value);
                }
            }
        }
    }
    if (!watch_count && record_count) {
        kprintf("  [probe] no read address could be watched\n");
    }
}
