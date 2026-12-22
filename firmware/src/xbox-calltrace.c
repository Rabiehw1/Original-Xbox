/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Kernel call tracing for titles. Every function export a title imports
 * is reached through a stub (xbox-calltrace-entry.asm), so the firmware can
 * keep the last calls -- ordinal, caller, result -- and print them when a
 * title crashes or gives up. Data exports are left alone. Original code.
 */
#include "mm.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "idt.h"
#include "xbox-kernel.h"
#include "xbox-thread.h"
#include "xbox-sync.h"
#include "cpu.h"
#include "sched.h"
#include "timer.h"
#include "xbox-calltrace.h"
#include "wait-trace.h"
#include "wait-probe.h"

#define DEPTH       64
#define RING        512
#define PENDING     0xFFFFFFFFu
#define FLASH_START 0xFFFC0000u

/* Each ten-byte thunk is assembled in flash. Only its resolved function
 * address varies at title bind time. Keeping generated code out of writable
 * counter and task-state pages also avoids the emulator's code-write checks. */
extern const uint8_t xbox_trace_stubs[][10];
extern const uint32_t xbox_trace_stub_count;
extern uint32_t xbox_trace_targets[];
static bool imports_traced;

static uint32_t counts[400];      /* calls per ordinal since the last report */

/* Only traced export ordinals and scheduler slots occur in the ring. */
_Static_assert(SCHED_TASK_COUNT <= UINT8_MAX, "trace task index");
struct record {
    uint32_t caller, result;
    uint16_t ordinal;
    uint8_t task;
    bool disc_check;
};
static struct record ring[RING] FW_PRIVATE_BSS;
static uint32_t ring_next;

static struct pending_call {
    uint32_t slot, caller, record, ordinal, own;
} shadow[SCHED_TASK_COUNT][DEPTH] FW_PRIVATE_BSS;

/* Each task's own last calls, so a stuck thread's history survives other
 * threads' busy loops overwriting the shared ring. Calls made by title
 * interrupt routines belong to no thread and are left out. */
#define TASK_RING 32
static struct task_call {
    uint32_t ordinal, caller, result, tick;
} task_ring[SCHED_TASK_COUNT][TASK_RING] FW_PRIVATE_BSS;
static uint32_t task_ring_next[SCHED_TASK_COUNT];
static uint32_t depth[SCHED_TASK_COUNT];

/* One tick per sample. Group nearby title instructions so a loop with
 * several basic blocks is visible. Kernel samples use exact call sites. */
#define SAMPLES 32
#define REGION_MASK 63u
struct sample {
    uint32_t site, ordinal, task, count, eip;
    uint32_t eax, ebx, ecx, edx, esi, edi, ebp, esp;
};
struct invalid_wait {
    uint32_t count, handle, caller;
};
static struct profile {
    struct invalid_wait invalid_waits[SCHED_TASK_COUNT];
    struct sample sites[SAMPLES];
    uint32_t title_ticks, kernel_ticks, reductions;
} profile;

void xbox_trace_reset(void)
{
    imports_traced = false;
    ring_next = 0;
    __builtin_memset(counts, 0, sizeof(counts));
    profile = (struct profile){0};
    for (unsigned t = 0; t < SCHED_TASK_COUNT; t++) {
        depth[t] = 0;
    }
    for (unsigned i = 0; i < RING; i++) {
        ring[i].ordinal = 0;
    }
}

uint32_t xbox_trace_wrap(uint32_t ordinal, uint32_t address)
{
    /* RtlRaiseException captures the actual return address as the guest PC
     * and restores it directly if a handler continues execution. */
    if (ordinal == 302) {
        return address;
    }
    /* Only functions: exports in flash. Data exports live in RAM. */
    if (address < FLASH_START || ordinal >= xbox_trace_stub_count) {
        return address;
    }
    xbox_trace_targets[ordinal] = address;
    imports_traced = true;
    return (uintptr_t)xbox_trace_stubs[ordinal];
}

static uint32_t task(void)
{
    uint32_t id = sched_running() ? sched_current_id() : 0;
    return id < SCHED_TASK_COUNT ? id : 0;
}

/* A title can take and release an uncontended lock millions of times
 * while unpacking a level. Count every call, but put only one in 256
 * in the history. Nested/unwound calls, ISRs and contention use the
 * normal entry path, which prunes the shadow stack and traces waits. */
uint32_t xbox_trace_try_lock(uint32_t ordinal, void *section)
{
    uint32_t flags = cpu_irq_save();
    bool done = false;
    if (!xbox_title_isr_depth && !depth[task()] && (counts[ordinal] & 255u)) {
        xbox_threads_check_reboot();
        done = xbox_sync_try_fast_lock(ordinal, section);
        counts[ordinal] += done;
    }
    cpu_irq_restore(flags);
    return done;
}

void xbox_trace_invalid_wait(uint32_t handle)
{
    uint32_t flags = cpu_irq_save();
    uint32_t t = task();
    struct invalid_wait *wait = &profile.invalid_waits[t];
    if (wait->count++ == 0) {
        wait->handle = handle;
        wait->caller = depth[t] ? shadow[t][depth[t] - 1].caller : 0;
    }
    cpu_irq_restore(flags);
}

/* Entries at or below a new call's return slot belong to calls that
 * already ended without returning here (an unwind, a thread exit), and
 * entries far from this stack belong to an earlier thread of this task. */
static void prune(uint32_t t, uint32_t slot)
{
    while (depth[t]) {
        uint32_t top = shadow[t][depth[t] - 1].slot;
        uint32_t distance = top > slot ? top - slot : slot - top;
        if (top > slot && distance < 0x100000u) {
            break;
        }
        depth[t]--;
    }
}

uint32_t xbox_trace_enter(uint32_t ordinal, uint32_t caller, uint32_t slot)
{
    uint32_t flags = cpu_irq_save();
    uint32_t t = task();
    prune(t, slot);
    if (!depth[t] && !xbox_title_isr_depth) {
        xbox_threads_check_reboot();
    }
    uint32_t r = ring_next++ % RING;
    ring[r].ordinal = ordinal;
    if (ordinal < sizeof(counts) / sizeof(counts[0])) {
        counts[ordinal]++;
    }
    ring[r].caller = caller;
    ring[r].result = PENDING;
    ring[r].task = t;
    ring[r].disc_check = false;
    uint32_t own = UINT32_MAX - TASK_RING;  /* never matches on return */
    if (!xbox_title_isr_depth) {
        own = task_ring_next[t]++;
        task_ring[t][own % TASK_RING] = (struct task_call){
            ordinal, caller, PENDING, timer_ticks()};
    }
    if (depth[t] < DEPTH) {
        shadow[t][depth[t]].slot = slot;
        shadow[t][depth[t]].caller = caller;
        shadow[t][depth[t]].record = ring_next - 1;
        shadow[t][depth[t]].ordinal = ordinal;
        shadow[t][depth[t]].own = own;
        depth[t]++;
    } else {
        /* The return address is already swapped, so this call could not
         * return correctly. Stop with a clear message instead. */
        kprintf("\n*** call trace too deep (task %u)\n", t);
        kprintf("[fw-status] crashed: call trace too deep\n");
        for (;;) {
            cpu_cli();
            cpu_hlt();
        }
    }
    cpu_irq_restore(flags);
    return xbox_trace_targets[ordinal];
}

uint32_t xbox_trace_leave(uint32_t result, uint32_t esp)
{
    uint32_t flags = cpu_irq_save();
    uint32_t t = task();
    /* The call that returned is the outermost one whose return slot lies
     * below the stack pointer it left; anything above it was unwound. */
    uint32_t k = 0;
    while (k < depth[t] && shadow[t][k].slot >= esp) {
        k++;
    }
    uint32_t caller = 0;
    bool outer_title_return = false;
    if (k < depth[t]) {
        caller = shadow[t][k].caller;
        /* Leave the stack as a plain call would: the return address in
         * its slot (see xbox_trace_exit). */
        *(volatile uint32_t *)(uintptr_t)shadow[t][k].slot = caller;
        uint32_t record = shadow[t][k].record;
        if (ring_next - record <= RING) {
            ring[record % RING].result = result;
        }
        uint32_t own = shadow[t][k].own;
        if (task_ring_next[t] - own <= TASK_RING) {
            task_ring[t][own % TASK_RING].result = result;
        }
        depth[t] = k;
        if (!k && !xbox_title_isr_depth) {
            xbox_threads_check_reboot();
            if (xbox_in_title_image(caller)) {
                xbox_threads_check_suspend();
                outer_title_return = true;
            }
        }
    }
    cpu_irq_restore(flags);
    if (outer_title_return) {
        sched_preempt_point();
    }
    if (!caller) {
        /* No record: this can't return anywhere. Say so and stop. */
        kprintf("\n*** call trace lost its return address (esp %08x)\n", esp);
        kprintf("[fw-status] crashed: call trace lost a return address\n");
        for (;;) {
            cpu_cli();
            cpu_hlt();
        }
    }
    return caller;
}

uint32_t xbox_trace_current_caller(void)
{
    uint32_t flags = cpu_irq_save();
    uint32_t t = task();
    uint32_t caller = depth[t] ? shadow[t][depth[t] - 1].caller : 0;
    cpu_irq_restore(flags);
    return caller;
}

/* Mark the exact NtDeviceIoControlFile call. A missing DVD status field
 * alone is common even in games that continue to play normally. */
void xbox_trace_note_disc_check(void)
{
    uint32_t flags = cpu_irq_save();
    uint32_t t = task();
    if (depth[t]) {
        uint32_t index = shadow[t][depth[t] - 1].record;
        if (ring_next - index <= RING) {
            ring[index % RING].disc_check = true;
        }
    }
    cpu_irq_restore(flags);
}

bool xbox_trace_disc_check_exit(void)
{
    /* The same thread closes the disc, allocates and persists launch
     * data, then reboots without making any other kernel calls. */
    static const uint16_t calls[] = {196, 187, 165, 178, 49};
    uint32_t flags = cpu_irq_save();
    uint32_t t = task();
    unsigned count = sizeof(calls) / sizeof(calls[0]);
    uint32_t first = ring_next - count;
    bool match = ring_next >= count && ring[first % RING].disc_check;
    for (unsigned i = 0; match && i < count; i++) {
        const struct record *r = &ring[(first + i) % RING];
        match = r->task == t && r->ordinal == calls[i] &&
                (i >= 2 || r->result == 0);
    }
    cpu_irq_restore(flags);
    return match;
}

bool xbox_trace_top_level_wait(unsigned task)
{
    if (depth[task] != 1) {
        return false;
    }
    switch (shadow[task][0].ordinal) {
    case 99: /* KeDelayExecutionThread */
    case 159: /* KeWaitForSingleObject */
    case 233: /* NtWaitForSingleObject */
    case 234: /* NtWaitForSingleObjectEx */
    case 235: /* NtWaitForMultipleObjectsEx */
        return true;
    default:
        return false;
    }
}

static bool same_call(const struct record *a, const struct record *b)
{
    return a->ordinal == b->ordinal && a->caller == b->caller &&
           a->task == b->task;
}

/* Print the last count calls, oldest first. Runs that repeat the previous
 * one or two calls (a loop) are folded into a single line. */
void xbox_trace_dump(unsigned count)
{
    if (!imports_traced) {
        return;
    }
    if (count > RING) {
        count = RING;
    }
    uint32_t total = ring_next < count ? ring_next : count;
    uint32_t start = ring_next - total;
    kprintf("  [kernel] last %u kernel calls, oldest first "
            "(ordinal, caller, task, result):\n", total);
    uint32_t folded = 0;
    for (uint32_t i = start; i != ring_next; i++) {
        const struct record *e = &ring[i % RING];
        bool repeat = (i - start >= 2 && same_call(e, &ring[(i - 2) % RING])) ||
                      (i - start >= 1 && same_call(e, &ring[(i - 1) % RING]));
        if (repeat && i + 1 != ring_next) {
            folded++;
            continue;
        }
        if (folded) {
            kprintf("  [kernel]   ... %u more calls repeating the lines above\n",
                    folded);
            folded = 0;
        }
        if (e->result == PENDING) {
            kprintf("  [kernel]   #%u from %08x task %u -> (no return yet)\n",
                    e->ordinal, e->caller, e->task);
        } else {
            kprintf("  [kernel]   #%u from %08x task %u -> %08x\n",
                    e->ordinal, e->caller, e->task, e->result);
        }
    }
}

void xbox_trace_sample(const struct isr_frame *f)
{
    if (!imports_traced) {
        return;
    }
    unsigned t = task();
    uint32_t site, ordinal = 0;
    if (xbox_in_title_image(f->eip)) {
        site = f->eip & ~REGION_MASK;
        profile.title_ticks++;
    } else if (f->eip >= FLASH_START && depth[t]) {
        const struct pending_call *call = &shadow[t][depth[t] - 1];
        if (!xbox_in_title_image(call->caller)) {
            return;
        }
        site = call->caller;
        ordinal = call->ordinal;
        profile.kernel_ticks++;
    } else {
        return;
    }

    struct sample *slot = NULL;
    for (unsigned i = 0; i < SAMPLES; i++) {
        struct sample *s = &profile.sites[i];
        if (s->count && s->site == site && s->ordinal == ordinal && s->task == t) {
            slot = s;
            break;
        }
        if (!s->count) {
            slot = s;
        }
    }
    if (!slot) {
        /* Misra-Gries: cancel one observation at every site and this
         * unmatched tick. Each round lowers any one count by at most one. */
        for (unsigned i = 0; i < SAMPLES; i++) {
            profile.sites[i].count--;
        }
        profile.reductions++;
        return;
    }
    *slot = (struct sample){
        .site = site, .ordinal = ordinal, .task = t, .count = slot->count + 1,
        .eip = f->eip, .eax = f->eax, .ebx = f->ebx, .ecx = f->ecx,
        .edx = f->edx, .esi = f->esi, .edi = f->edi, .ebp = f->ebp,
        /* Same-privilege interrupt: the interrupted stack starts just
         * past eip, cs and eflags. */
        .esp = (uint32_t)(uintptr_t)&f->eflags + 4,
    };
}

/*
 * A title thread that spends nearly a whole report period at one place
 * without kernel calls is usually polling memory or hardware. Print the
 * data its registers point to (64 bytes each), so the log shows what it
 * waits on. Bytes from executable title sections are never printed.
 */
#define DUMP_BYTES 64

static void dump_pointer(const char *reg, uint32_t address)
{
    uint32_t start = address & ~3u;
    if (start < 0x1000 || !mm_ram_range_present(start, DUMP_BYTES)) {
        return;
    }
    if (xbox_in_title_code(start, DUMP_BYTES)) {
        kprintf("  [kernel]     %s=%08x points into title code; not shown\n",
                reg, address);
        return;
    }
    const volatile uint32_t *words = (const volatile uint32_t *)(uintptr_t)start;
    for (unsigned row = 0; row < DUMP_BYTES / 16; row++) {
        kprintf("  [kernel]     %s %08x: %08x %08x %08x %08x\n",
                row ? "   " : reg, start + row * 16, words[row * 4],
                words[row * 4 + 1], words[row * 4 + 2], words[row * 4 + 3]);
    }
}

static void dump_task_calls(uint32_t t)
{
    uint32_t now = timer_ticks();
    uint32_t total = task_ring_next[t] < TASK_RING ? task_ring_next[t] : TASK_RING;
    kprintf("  [kernel]   task %u's last %u kernel calls, oldest first:\n", t, total);
    for (uint32_t i = task_ring_next[t] - total; i != task_ring_next[t]; i++) {
        const struct task_call *c = &task_ring[t][i % TASK_RING];
        if (c->result == PENDING) {
            kprintf("  [kernel]     #%u from %08x, %u ms ago -> (no return yet)\n",
                    c->ordinal, c->caller, now - c->tick);
        } else {
            kprintf("  [kernel]     #%u from %08x, %u ms ago -> %08x\n",
                    c->ordinal, c->caller, now - c->tick, c->result);
        }
    }
}

void xbox_trace_dump_task(unsigned task)
{
    if (task < SCHED_TASK_COUNT) {
        dump_task_calls(task);
    }
}

static void dump_stuck(const struct sample *s)
{
    dump_task_calls(s->task);
    kprintf("  [kernel]   task %u stuck at %08x: data at its registers "
            "(esp=%08x ebp=%08x)\n", s->task, s->eip, s->esp, s->ebp);
    const struct { const char *name; uint32_t value; } regs[] = {
        { "eax", s->eax }, { "ebx", s->ebx }, { "ecx", s->ecx },
        { "edx", s->edx }, { "esi", s->esi }, { "edi", s->edi },
        { "ebp", s->ebp }, { "esp", s->esp },
    };
    uint32_t values[8];
    for (unsigned i = 0; i < 8; i++) {
        values[i] = regs[i].value;
    }
    wait_probe_request(s->task, s->eip, s->esp, values);
    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        bool repeat = false;
        for (unsigned j = 0; j < i; j++) {
            repeat |= (regs[j].value & ~3u) == (regs[i].value & ~3u);
        }
        if (!repeat) {
            dump_pointer(regs[i].name, regs[i].value);
        }
    }
}

static void report_samples(struct profile *snapshot)
{
    uint32_t ticks = snapshot->title_ticks + snapshot->kernel_ticks;
    kprintf("  [kernel] CPU samples: %u in title, %u in kernel calls, "
            "counts below may undercount by up to %u\n",
            snapshot->title_ticks, snapshot->kernel_ticks, snapshot->reductions);
    for (unsigned shown = 0; shown < 5; shown++) {
        struct sample *best = NULL;
        for (unsigned i = 0; i < SAMPLES; i++) {
            struct sample *s = &snapshot->sites[i];
            if (s->count && (!best || s->count > best->count)) {
                best = s;
            }
        }
        if (!best) {
            break;
        }
        if (best->ordinal) {
            kprintf("  [kernel]   task %u in #%u from %08x x%u\n",
                    best->task, best->ordinal, best->site, best->count);
        } else {
            kprintf("  [kernel]   task %u title region %08x x%u eip=%08x "
                    "eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x\n",
                    best->task, best->site, best->count, best->eip,
                    best->eax, best->ebx, best->ecx, best->edx, best->esi, best->edi);
            if (ticks && best->count >= ticks / 10 * 9) {
                dump_stuck(best);
            }
        }
        best->count = 0;
    }
}

/* Activity report: how often each export was called since the last report,
 * and the latest call on each task. Shows what a title that neither crashes
 * nor draws is busy with. */
void xbox_trace_activity(void)
{
    if (!imports_traced) {
        return;
    }
    uint32_t flags = cpu_irq_save();
    uint32_t copy[400];
    for (unsigned i = 0; i < 400; i++) {
        copy[i] = counts[i];
        counts[i] = 0;
    }
    struct profile snapshot = profile;
    profile = (struct profile){0};
    struct record last[SCHED_TASK_COUNT] = {0};
    struct {
        uint32_t ordinal, caller;
        const void *object;
    } blocked[SCHED_TASK_COUNT] = {0};
    uint32_t total = ring_next < RING ? ring_next : RING;
    for (uint32_t i = ring_next - total; i != ring_next; i++) {
        uint32_t t = ring[i % RING].task;
        if (t < SCHED_TASK_COUNT) {
            last[t] = ring[i % RING];
        }
    }
    for (unsigned t = 0; t < SCHED_TASK_COUNT; t++) {
        const void *object = sched_wait_object(t);
        if (depth[t] && object) {
            const struct pending_call *call = &shadow[t][depth[t] - 1];
            blocked[t].ordinal = call->ordinal;
            blocked[t].caller = call->caller;
            blocked[t].object = object;
        }
    }
    cpu_irq_restore(flags);
    kprintf("  [kernel] free pages %u; activity:", mm_free_page_count());
    unsigned shown = 0;
    for (unsigned i = 0; i < 400; i++) {
        if (copy[i]) {
            kprintf(" #%u x%u", i, copy[i]);
            shown++;
        }
    }
    kprintf(shown ? "\n" : " no kernel calls\n");
    report_samples(&snapshot);
    for (unsigned t = 0; t < SCHED_TASK_COUNT; t++) {
        const struct invalid_wait *wait = &snapshot.invalid_waits[t];
        if (wait->count) {
            kprintf("  [kernel]   task %u: %u invalid waits in #234; first handle=%08x "
                    "caller=%08x\n", t, wait->count, wait->handle, wait->caller);
        }
        if (blocked[t].ordinal) {
            kprintf("  [kernel]   task %u blocked in #%u from %08x on %08x\n",
                    t, blocked[t].ordinal, blocked[t].caller, (uint32_t)blocked[t].object);
        } else if (last[t].ordinal) {
            const struct record *e = &last[t];
            kprintf("  [kernel]   task %u last: #%u from %08x -> %08x%s\n", t,
                    e->ordinal, e->caller, e->result,
                    e->result == PENDING ? " (in the call)" : "");
        }
    }
    wait_trace_report();
    wait_probe_report();
}
