/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Kernel dispatcher services for titles: IRQL, DPCs, timers, waits on
 * dispatcher objects, interrupt objects, stalls, floating-point state and
 * system time.
 *
 * Sources: signatures and the KDPC, KTIMER, DISPATCHER_HEADER, KINTERRUPT
 * and KFLOATING_SAVE layouts from XboxDev/nxdk's xboxkrnl.h; IRQL, DPC,
 * timer and wait semantics from Microsoft's public WDK documentation; the
 * console's interrupt wiring (USB IRQ 1/9, NIC 4, APU 5, AC97 6, IDE 14,
 * GPU 3 via PIRQ C) and the routing register values from the emulated
 * chipset in hw/xbox/xbox_pci.c; 8259 ELCR and 8254 channel 2 from their
 * public datasheets. Original code.
 *
 * Model: one CPU. IRQL is a single variable. At DISPATCH_LEVEL task
 * switches are held off; above it, interrupts are disabled. DPCs run on a
 * kernel task, or immediately when IRQL drops below DISPATCH_LEVEL. Timers
 * are checked every 1 ms tick.
 */
#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "cpu.h"
#include "idt.h"
#include "io.h"
#include "kapi.h"
#include "pci.h"
#include "pic.h"
#include "sched.h"
#include "timer.h"
#include "xbe-tls.h"
#include "xbox-kernel.h"
#include "xbox-thread.h"
#include "xbox-sync.h"
#include "xbox-timer.h"
#include "wait-trace.h"

#define STDCALL  __attribute__((stdcall))
#define FASTCALL __attribute__((fastcall))

#define PASSIVE_LEVEL  0
#define DISPATCH_LEVEL 2
#define PROFILE_LEVEL  26
#define HIGH_LEVEL     31

#define STATUS_SUCCESS 0x00000000u
#define STATUS_TIMEOUT 0x00000102u

/* Dispatcher object types (DISPATCHER_HEADER.Type). */
#define TYPE_EVENT_NOTIFICATION 0
#define TYPE_EVENT_SYNC         1
#define TYPE_MUTANT             2
#define TYPE_SEMAPHORE          5
#define TYPE_TIMER_NOTIFICATION 8
#define TYPE_TIMER_SYNC         9

struct kdpc {
    int16_t type;
    uint8_t inserted, padding;
    struct list_entry list;
    uint32_t routine, context, argument1, argument2;
};

struct kinterrupt {
    uint32_t routine, context, level, irql;
    uint8_t connected, share, mode, padding;
    uint32_t service_count;
    uint32_t dispatch_code[22];
};

struct kmutant {
    struct dispatcher_header header;
    struct list_entry mutant_list;
    uint32_t owner;
    uint8_t abandoned;
};

_Static_assert(sizeof(struct dispatcher_header) == 16, "DISPATCHER_HEADER");
_Static_assert(sizeof(struct kdpc) == 0x1C, "KDPC");
_Static_assert(offsetof(struct ktimer, dpc) == 0x20, "KTIMER");
_Static_assert(sizeof(struct ktimer) == 0x28, "KTIMER");
_Static_assert(offsetof(struct kinterrupt, service_count) == 0x14, "KINTERRUPT");

/* ---- shared state ------------------------------------------------------- */

static volatile uint8_t irql = PASSIVE_LEVEL;
static uint32_t irq_saved_flags;
/* IRQL is per task: what a task had when it was switched out. */
static uint8_t task_irql[SCHED_TASK_COUNT];
static uint32_t task_irq_flags[SCHED_TASK_COUNT];

static void switch_irql(unsigned from, unsigned to)
{
    task_irql[from] = irql;
    task_irq_flags[from] = irq_saved_flags;
    irql = task_irql[to];
    irq_saved_flags = task_irq_flags[to];
}
static bool running;
static uint64_t boot_time_100ns;
static uint32_t tsc_per_us = 1;

/* The MCPX exposes a 32-bit 3.375 MHz clock in LPC BAR0 + 8.
 * See hw/xbox/acpi_xbox.c and include/hw/acpi/acpi.h. */
#define MCPX_PM_HZ 3375000u
static uint16_t pm_timer_port;
static uint64_t pm_counter;

#define MAX_DPCS   64
#define MAX_TIMERS 64
static struct kdpc *dpc_queue[MAX_DPCS];
static uint32_t dpc_count;
static struct kapi_event dpc_event;
static volatile bool dpc_stop;
static struct kapi_semaphore dpc_stopped;

static struct {
    struct ktimer *timer;
    uint32_t expiry, period;
} timers[MAX_TIMERS];
static uint32_t timer_count;

static struct kinterrupt *connected[16];
static bool routing_done;

/* 64-by-32 division without a runtime helper: two 32-bit divides. */
static uint64_t div_u64(uint64_t n, uint32_t d, uint32_t *rem)
{
    uint32_t hi = (uint32_t)(n >> 32), lo = (uint32_t)n;
    uint32_t q_hi = hi / d, r = hi % d, q_lo;
    __asm__("divl %4" : "=a"(q_lo), "=d"(r) : "a"(lo), "d"(r), "rm"(d));
    if (rem) {
        *rem = r;
    }
    return ((uint64_t)q_hi << 32) | q_lo;
}

static uint64_t STDCALL ke_query_interrupt_time(void)
{
    return timer_ticks64() * (10000000u / TIMER_HZ);
}

static uint64_t STDCALL ke_query_performance_frequency(void)
{
    return MCPX_PM_HZ;
}

static uint64_t STDCALL ke_query_performance_counter(void)
{
    if (!pm_timer_port) {
        return timer_ticks64() * (MCPX_PM_HZ / TIMER_HZ);
    }
    uint32_t flags = cpu_irq_save();
    pm_counter += (uint32_t)(inl(pm_timer_port) - (uint32_t)pm_counter);
    uint64_t value = pm_counter;
    cpu_irq_restore(flags);
    return value;
}

uint64_t xbox_system_time(void)
{
    return boot_time_100ns + ke_query_interrupt_time();
}

/* Days from 1970-01-01 to y-m-d (proleptic Gregorian; the public-domain
 * "days from civil" algorithm). */
static int32_t days_from_civil(int32_t y, uint32_t m, uint32_t d)
{
    y -= m <= 2;
    int32_t era = (y >= 0 ? y : y - 399) / 400;
    uint32_t yoe = (uint32_t)(y - era * 400);
    uint32_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int32_t)doe - 719468;
}

/* ---- IRQL ----------------------------------------------------------------- */

/* Interrupts and DPCs borrow the interrupted title thread's FS. Firmware
 * tasks use the main title's processor block when entering a callback. */
static uint16_t context_fs(void)
{
    uint16_t fs;
    __asm__ volatile("mov %%fs, %0" : "=r"(fs));
    return fs >= 0x18 ? fs : xbox_title_fs();
}

static void set_context_irql(uint8_t level)
{
    struct title_pcr *pcr = xbe_tls_pcr(context_fs());
    irql = level;
    if (pcr) {
        pcr->irql = level;
    }
}

static uint8_t raise_to(uint8_t new_irql)
{
    uint8_t old = irql;
    if (new_irql <= old) {
        return old;
    }
    if (old < DISPATCH_LEVEL && new_irql >= DISPATCH_LEVEL) {
        sched_preempt_disable();
    }
    if (old <= DISPATCH_LEVEL && new_irql > DISPATCH_LEVEL) {
        irq_saved_flags = cpu_irq_save();
    }
    set_context_irql(new_irql);
    return old;
}

static void run_dpcs(void);

static void lower_to(uint8_t new_irql)
{
    uint8_t old = irql;
    if (new_irql >= old) {
        return;
    }
    set_context_irql(new_irql);
    if (old > DISPATCH_LEVEL && new_irql <= DISPATCH_LEVEL) {
        cpu_irq_restore(irq_saved_flags);
    }
    if (old >= DISPATCH_LEVEL && new_irql < DISPATCH_LEVEL) {
        sched_preempt_enable();
        if (dpc_count && sched_current_id() != 0) {
            run_dpcs();
        }
    }
}

static uint8_t FASTCALL kf_raise_irql(uint8_t new_irql)
{
    return raise_to(new_irql);
}

static void FASTCALL kf_lower_irql(uint8_t new_irql)
{
    lower_to(new_irql);
}

/* KeGetCurrentIrql and KeGetCurrentThread: the PCR holds both, the IRQL
 * at FS:[0x24] and the PRCB's CurrentThread at FS:[0x28] (KPCR and KPRCB
 * layouts from nxdk's xboxkrnl.h). Each title thread's FS points at its
 * own PCR, whose CurrentThread is that thread's KTHREAD. */
static uint8_t STDCALL ke_get_current_irql(void)
{
    return irql;
}

static void *STDCALL ke_get_current_thread(void)
{
    void *thread;
    __asm__ volatile ("movl %%fs:0x28, %0" : "=r"(thread));
    return thread;
}

static uint8_t STDCALL ke_raise_irql_to_dpc_level(void)
{
    return raise_to(DISPATCH_LEVEL);
}

/* ---- DPCs ----------------------------------------------------------------- */

static void STDCALL ke_initialize_dpc(struct kdpc *dpc, uint32_t routine,
                                      uint32_t context)
{
    dpc->type = 19;     /* DpcObject */
    dpc->inserted = 0;
    dpc->routine = routine;
    dpc->context = context;
}

static bool queue_dpc(struct kdpc *dpc, uint32_t a1, uint32_t a2)
{
    uint32_t flags = cpu_irq_save();
    bool ok = !dpc->inserted && dpc_count < MAX_DPCS;
    if (ok) {
        dpc->inserted = 1;
        dpc->argument1 = a1;
        dpc->argument2 = a2;
        dpc_queue[dpc_count++] = dpc;
        kapi_event_signal(&dpc_event);
    } else if (!dpc->inserted) {
        kprintf("  [kernel] DPC queue full, dropping a DPC\n");
    }
    cpu_irq_restore(flags);
    return ok;
}

static uint8_t STDCALL ke_insert_queue_dpc(struct kdpc *dpc, uint32_t a1,
                                           uint32_t a2)
{
    return queue_dpc(dpc, a1, a2);
}

static uint8_t STDCALL ke_remove_queue_dpc(struct kdpc *dpc)
{
    uint32_t flags = cpu_irq_save();
    bool removed = false;
    for (uint32_t i = 0; i < dpc_count; i++) {
        if (dpc_queue[i] == dpc) {
            for (; i + 1 < dpc_count; i++) {
                dpc_queue[i] = dpc_queue[i + 1];
            }
            dpc_count--;
            dpc->inserted = 0;
            removed = true;
            break;
        }
    }
    cpu_irq_restore(flags);
    return removed;
}

static uint8_t STDCALL ke_is_executing_dpc(void)
{
    struct title_pcr *pcr = xbe_tls_pcr(context_fs());
    return pcr && pcr->prcb_data.dpc_active;
}

/* Run queued DPCs at DISPATCH_LEVEL with the current thread's FS. */
static void run_dpcs(void)
{
    uint8_t old = raise_to(DISPATCH_LEVEL);
    for (;;) {
        uint32_t flags = cpu_irq_save();
        struct kdpc *dpc = NULL;
        uint32_t routine = 0, args[4];
        if (dpc_count) {
            dpc = dpc_queue[0];
            for (uint32_t i = 1; i < dpc_count; i++) {
                dpc_queue[i - 1] = dpc_queue[i];
            }
            dpc_count--;
            routine = dpc->routine;
            args[0] = (uint32_t)dpc;
            args[1] = dpc->context;
            args[2] = dpc->argument1;
            args[3] = dpc->argument2;
            dpc->inserted = 0;
        }
        cpu_irq_restore(flags);
        if (!dpc) {
            break;
        }
        uint16_t fs = context_fs();
        struct title_pcr *pcr = xbe_tls_pcr(fs);
        uint32_t previous = 0;
        if (pcr) {
            previous = pcr->prcb_data.dpc_active;
            pcr->prcb_data.dpc_active = 1;
        }
        xbox_call_title(fs, routine, 4, args);
        if (pcr) {
            pcr->prcb_data.dpc_active = previous;
        }
    }
    lower_to(old);
}

static void dpc_task(void *arg)
{
    (void)arg;
    while (!dpc_stop) {
        kapi_event_wait(&dpc_event, KAPI_WAIT_FOREVER);
        if (!dpc_stop) {
            run_dpcs();
        }
    }
    kapi_semaphore_release(&dpc_stopped, 1);
}

/* ---- dispatcher objects and waits ------------------------------------------ */

static bool synchronization_type(uint8_t type)
{
    return type == TYPE_EVENT_SYNC || type == TYPE_TIMER_SYNC;
}

/* With interrupts off: signal an object and wake its waiters. */
void xbox_ke_signal_object(void *object)
{
    struct dispatcher_header *h = object;
    bool sync = synchronization_type(h->type);
    unsigned woken = sched_wake(object, sync ? 1 : UINT32_MAX);
    /* Event waiters (xbox-sync.c) take the signal when woken; timer
     * waiters (xbox_ke_wait) re-check the state, so timers stay set. */
    h->signal_state = h->type == TYPE_EVENT_SYNC ? !woken : 1;
    wait_trace(WT_SIGNAL, object, (uint32_t)h->signal_state, woken << 16);
}

/* With interrupts off: take the object if it's signalled. */
static bool try_acquire(struct dispatcher_header *h)
{
    switch (h->type) {
    case TYPE_SEMAPHORE:
        if (h->signal_state > 0) {
            h->signal_state--;
            return true;
        }
        return false;
    case TYPE_MUTANT: {
        struct kmutant *m = (struct kmutant *)h;
        uint32_t me = sched_current_id() + 1;
        if (h->signal_state > 0 || m->owner == me) {
            h->signal_state--;
            m->owner = me;
            return true;
        }
        return false;
    }
    default:
        if (h->signal_state > 0) {
            if (synchronization_type(h->type)) {
                h->signal_state = 0;
            }
            return true;
        }
        return false;
    }
}

/* Timeout in 100 ns units: NULL = forever, negative = relative, positive =
 * absolute system time. Returns milliseconds, or KAPI_WAIT_FOREVER. */
uint32_t xbox_timeout_ms(const int64_t *timeout)
{
    if (!timeout) {
        return KAPI_WAIT_FOREVER;
    }
    int64_t t = *timeout;
    uint64_t span;
    if (t < 0) {
        span = 0u - (uint64_t)t;
    } else {
        uint64_t now = xbox_system_time();
        span = (uint64_t)t > now ? (uint64_t)t - now : 0;
    }
    uint32_t rem;
    uint64_t ms = div_u64(span, 10000u, &rem);
    ms += rem != 0;
    return ms > INT32_MAX ? INT32_MAX : (uint32_t)ms;
}

/* KeWaitForSingleObject for objects other than events (timers,
 * semaphores, mutants); xbox-sync.c handles events and calls this. */
uint32_t xbox_ke_wait(void *object, const int64_t *timeout)
{
    struct dispatcher_header *h = object;
    uint32_t limit = xbox_timeout_ms(timeout);
    uint32_t start = timer_ticks();
    uint32_t flags = cpu_irq_save();

    for (;;) {
        if (try_acquire(h)) {
            wait_trace(WT_DONE, h, STATUS_SUCCESS, 159);
            cpu_irq_restore(flags);
            return STATUS_SUCCESS;
        }
        uint32_t remaining = KAPI_WAIT_FOREVER;
        if (limit != KAPI_WAIT_FOREVER) {
            uint32_t elapsed = timer_ticks() - start;
            if (elapsed >= limit) {
                wait_trace(WT_DONE, h, STATUS_TIMEOUT, 159);
                cpu_irq_restore(flags);
                return STATUS_TIMEOUT;
            }
            remaining = limit - elapsed;
        }
        if (sched_running() && sched_current_id() != 0) {
            sched_block(h, remaining);
        } else {
            cpu_sti();
            cpu_hlt();
            cpu_cli();
        }
    }
}

static bool dispatcher_ready(const struct dispatcher_header *h)
{
    if (h->type == TYPE_MUTANT &&
        ((const struct kmutant *)h)->owner == sched_current_id() + 1) {
        return true;
    }
    return h->signal_state > 0;
}

static uint32_t wait_multiple_objects(uint32_t count, void *const objects[],
                                      uint32_t wait_type, uint32_t reason,
                                      int8_t mode, uint8_t alertable,
                                      const int64_t *timeout, void *blocks)
{
    (void)reason;
    (void)blocks;
    uint32_t flags = xbox_sync_take_wait_flags(cpu_irq_save());
    if (!objects || !count || count > 64 || wait_type > 1 ||
        mode < 0 || mode > 1) {
        cpu_irq_restore(flags);
        return 0xc000000du;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!objects[i]) {
            cpu_irq_restore(flags);
            return 0xc000000du;
        }
        if (wait_type == 0) {
            for (uint32_t j = 0; j < i; j++) {
                if (objects[i] == objects[j]) {
                    cpu_irq_restore(flags);
                    return 0xc000000du;
                }
            }
        }
    }
    uint32_t limit = xbox_timeout_ms(timeout);
    uint32_t start = timer_ticks();
    for (;;) {
        uint32_t ready = 0;
        for (uint32_t i = 0; i < count; i++) {
            struct dispatcher_header *h = objects[i];
            if (dispatcher_ready(h)) {
                if (wait_type == 1) {
                    try_acquire(h);
                    cpu_irq_restore(flags);
                    return i;
                }
                ready++;
            }
        }
        if (ready == count) {
            for (uint32_t i = 0; i < count; i++) {
                try_acquire(objects[i]);
            }
            cpu_irq_restore(flags);
            return STATUS_SUCCESS;
        }
        cpu_irq_restore(flags);
        if (alertable && xbox_thread_alertable_sleep(0)) {
            return 0xc0u;
        }
        if (limit != KAPI_WAIT_FOREVER && timer_ticks() - start >= limit) {
            return STATUS_TIMEOUT;
        }
        sched_sleep(1);
        flags = cpu_irq_save();
    }
}

static uint32_t STDCALL ke_wait_multiple(uint32_t count, void *const objects[],
                                         uint32_t wait_type, uint32_t reason,
                                         int8_t mode, uint8_t alertable,
                                         const int64_t *timeout, void *blocks)
{
    if (objects && count <= 64) {
        wait_trace_poll_begin((const void *const *)objects, count, 158);
    }
    uint32_t status = wait_multiple_objects(count, objects, wait_type, reason,
                                            mode, alertable, timeout, blocks);
    wait_trace_poll_end();
    wait_trace(WT_DONE, objects && count ? objects[0] : NULL, status, 158);
    return status;
}

/* ---- semaphores and mutants (nxdk xboxkrnl.h KSEMAPHORE, KMUTANT) ---------- */

struct ksemaphore {
    struct dispatcher_header header;
    int32_t limit;
};

_Static_assert(sizeof(struct ksemaphore) == 0x14, "KSEMAPHORE");
_Static_assert(sizeof(struct kmutant) == 0x20, "KMUTANT");

static void STDCALL ke_initialize_semaphore(struct ksemaphore *semaphore,
                                            int32_t count, int32_t limit)
{
    semaphore->header.type = TYPE_SEMAPHORE;
    semaphore->header.absolute = 0;
    semaphore->header.size = sizeof(*semaphore) / 4;
    semaphore->header.inserted = 0;
    semaphore->header.signal_state = count;
    semaphore->header.wait_list.flink = semaphore->header.wait_list.blink =
        (uint32_t)&semaphore->header.wait_list;
    semaphore->limit = limit;
}

static int32_t STDCALL ke_release_semaphore(struct ksemaphore *semaphore,
                                            int32_t increment, int32_t adjustment,
                                            uint8_t wait)
{
    (void)increment;
    (void)wait; /* Single CPU: the release and the next wait need no handoff. */
    uint32_t flags = cpu_irq_save();
    int32_t previous = semaphore->header.signal_state;
    int32_t limit = semaphore->limit;
    if (adjustment <= 0 || previous > limit - adjustment) {
        cpu_irq_restore(flags);
        kprintf("  [kernel] KeReleaseSemaphore %08x: count %d + %d over limit %d\n",
                (uint32_t)semaphore, previous, adjustment, limit);
        return previous;
    }
    semaphore->header.signal_state = previous + adjustment;
    /* Waiters in xbox_ke_wait take the count themselves when they run. */
    unsigned woken = sched_wake(semaphore, (unsigned)adjustment);
    wait_trace(WT_SIGNAL, semaphore, (uint32_t)semaphore->header.signal_state,
               132 | woken << 16);
    cpu_irq_restore(flags);
    return previous;
}

static void STDCALL ke_initialize_mutant(struct kmutant *mutant, uint8_t initial_owner)
{
    mutant->header.type = TYPE_MUTANT;
    mutant->header.absolute = 0;
    mutant->header.size = sizeof(*mutant) / 4;
    mutant->header.inserted = 0;
    mutant->header.signal_state = initial_owner ? 0 : 1;
    mutant->header.wait_list.flink = mutant->header.wait_list.blink =
        (uint32_t)&mutant->header.wait_list;
    mutant->mutant_list.flink = mutant->mutant_list.blink = 0;
    mutant->owner = initial_owner ? sched_current_id() + 1 : 0;
    mutant->abandoned = 0;
}

static int32_t STDCALL ke_release_mutant(struct kmutant *mutant, int32_t increment,
                                         uint8_t abandoned, uint8_t wait)
{
    (void)increment;
    (void)wait;
    uint32_t flags = cpu_irq_save();
    int32_t previous = mutant->header.signal_state;
    if (abandoned) {
        mutant->header.signal_state = 1;
        mutant->abandoned = 1;
    } else if (mutant->owner != sched_current_id() + 1) {
        cpu_irq_restore(flags);
        kprintf("  [kernel] KeReleaseMutant %08x: not the owner\n", (uint32_t)mutant);
        return previous;
    } else {
        mutant->header.signal_state++;
    }
    unsigned woken = 0;
    if (mutant->header.signal_state > 0) {
        mutant->header.signal_state = 1;
        mutant->owner = 0;
        woken = sched_wake(mutant, 1);
    }
    wait_trace(WT_SIGNAL, mutant, (uint32_t)mutant->header.signal_state,
               131 | woken << 16);
    cpu_irq_restore(flags);
    return previous;
}

/* ---- timers ----------------------------------------------------------------- */

void STDCALL ke_initialize_timer_ex(struct ktimer *timer, uint32_t type)
{
    timer->header.type = (uint8_t)(TYPE_TIMER_NOTIFICATION + (type ? 1 : 0));
    timer->header.absolute = 0;
    timer->header.size = sizeof(*timer) / 4;
    timer->header.inserted = 0;
    timer->header.signal_state = 0;
    timer->header.wait_list.flink = timer->header.wait_list.blink =
        (uint32_t)&timer->header.wait_list;
    timer->due_low = timer->due_high = 0;
    timer->dpc = NULL;
    timer->period = 0;
}

/* With interrupts off. */
static bool remove_timer(struct ktimer *timer)
{
    for (uint32_t i = 0; i < timer_count; i++) {
        if (timers[i].timer == timer) {
            timers[i] = timers[--timer_count];
            timer->header.inserted = 0;
            return true;
        }
    }
    return false;
}

uint8_t STDCALL ke_set_timer_ex(struct ktimer *timer, uint32_t due_low,
                                       int32_t due_high, int32_t period,
                                       struct kdpc *dpc)
{
    int64_t due = ((int64_t)due_high << 32) | due_low;
    uint32_t ms = xbox_timeout_ms(&due);
    uint32_t flags = cpu_irq_save();
    bool was_inserted = remove_timer(timer);

    timer->due_low = due_low;
    timer->due_high = (uint32_t)due_high;
    timer->dpc = dpc;
    timer->period = period > 0 ? period : 0;
    timer->header.signal_state = 0;
    if (timer_count < MAX_TIMERS) {
        timers[timer_count].timer = timer;
        timers[timer_count].expiry = timer_ticks() + (ms ? ms : 0);
        timers[timer_count].period = period > 0 ? (uint32_t)period : 0;
        timer_count++;
        timer->header.inserted = 1;
    } else {
        kprintf("  [kernel] too many active timers\n");
    }
    cpu_irq_restore(flags);
    return was_inserted;
}

static uint8_t STDCALL ke_set_timer(struct ktimer *timer, uint32_t due_low,
                                    int32_t due_high, struct kdpc *dpc)
{
    return ke_set_timer_ex(timer, due_low, due_high, 0, dpc);
}

uint8_t STDCALL ke_cancel_timer(struct ktimer *timer)
{
    uint32_t flags = cpu_irq_save();
    bool was_inserted = remove_timer(timer);
    cpu_irq_restore(flags);
    return was_inserted;
}

/* Called with interrupts off, like other reads of the timer list. */
int64_t xbox_timer_remaining(const struct ktimer *timer)
{
    for (uint32_t i = 0; i < timer_count; i++) {
        if (timers[i].timer == timer) {
            int32_t ms = (int32_t)(timers[i].expiry - timer_ticks());
            return ms > 0 ? (int64_t)ms * 10000 : 0;
        }
    }
    return 0;
}

void xbox_ke_tick(void)
{
    /* Sample between 32-bit wraps even if no title queries the clock. */
    if (pm_timer_port && !(timer_ticks() & 0xffffu)) {
        ke_query_performance_counter();
    }
    if (!running || !timer_count) {
        return;
    }
    uint32_t now = timer_ticks();
    for (uint32_t i = 0; i < timer_count;) {
        struct ktimer *t = timers[i].timer;
        if ((int32_t)(now - timers[i].expiry) < 0) {
            i++;
            continue;
        }
        xbox_ke_signal_object(t);
        if (t->dpc) {
            uint64_t st = xbox_system_time();
            queue_dpc(t->dpc, (uint32_t)st, (uint32_t)(st >> 32));
        }
        if (timers[i].period) {
            timers[i].expiry += timers[i].period;
            i++;
        } else {
            timers[i] = timers[--timer_count];
            t->header.inserted = 0;
        }
    }
}

static void STDCALL ke_query_system_time(int64_t *out)
{
    *out = (int64_t)xbox_system_time();
}

/* ---- interrupts --------------------------------------------------------------- */

static void program_routing(void)
{
    if (routing_done) {
        return;
    }
    /* MCPX LPC bridge 00:01.0: internal devices (USB0 1, USB1 9, NIC 4,
     * APU 5, AC97 6, IDE 14) and PIRQ C -> IRQ 3 for the GPU. */
    pci_write32(0, 1, 0, 0x6C, 0x0E065491u);
    pci_write32(0, 1, 0, 0x68, 0x00031000u);
    routing_done = true;
}

static void set_level_triggered(uint32_t line, bool level)
{
    uint16_t port = line < 8 ? 0x4D0 : 0x4D1;
    uint8_t bit = (uint8_t)(1u << (line & 7));
    uint8_t v = inb(port);
    outb(port, level ? (v | bit) : (v & ~bit));
}

static uint32_t STDCALL hal_get_interrupt_vector(uint32_t level,
                                                 uint8_t *irql_out)
{
    if (level >= 16) {
        return 0;
    }
    if (irql_out) {
        *irql_out = (uint8_t)(PROFILE_LEVEL - level);
    }
    return IRQ_BASE_VECTOR + level;
}

static void STDCALL ke_initialize_interrupt(struct kinterrupt *intr,
                                            uint32_t routine, uint32_t context,
                                            uint32_t vector, uint8_t irql_value,
                                            uint32_t mode, uint8_t share)
{
    intr->routine = routine;
    intr->context = context;
    intr->level = vector - IRQ_BASE_VECTOR;
    intr->irql = irql_value;
    intr->connected = 0;
    intr->share = share;
    intr->mode = (uint8_t)mode;
    intr->service_count = 0;
}

volatile uint32_t xbox_title_isr_depth;

static void title_isr(struct isr_frame *f)
{
    uint32_t line = f->vector - IRQ_BASE_VECTOR;
    struct kinterrupt *intr = line < 16 ? connected[line] : NULL;
    if (!intr) {
        return;
    }
    uint8_t old = irql;
    set_context_irql((uint8_t)intr->irql);
    uint32_t args[2] = { (uint32_t)intr, intr->context };
    bool first_usb_irq = (line == 1 || line == 9) && intr->service_count == 0;
    if (first_usb_irq) {
        kprintf("  [kernel] USB IRQ %u entered title ISR\n", line);
    }
    xbox_title_isr_depth++;
    uint8_t handled = (uint8_t)xbox_call_title(context_fs(), intr->routine, 2, args);
    xbox_title_isr_depth--;
    intr->service_count++;
    set_context_irql(old);
    if (first_usb_irq) {
        kprintf("  [kernel] USB IRQ %u title ISR returned %u\n", line, handled);
    }
}

static uint8_t STDCALL ke_connect_interrupt(struct kinterrupt *intr)
{
    uint32_t line = intr->level;
    /* IRQ 0 is the system timer and IRQ 2 the PIC cascade. */
    if (line >= 16 || line == 0 || line == 2 || intr->connected) {
        return 0;
    }
    uint32_t flags = cpu_irq_save();
    bool ok = connected[line] == NULL;
    if (ok) {
        program_routing();
        set_level_triggered(line, intr->mode == 0);  /* 0 = LevelSensitive */
        connected[line] = intr;
        intr->connected = 1;
        irq_set_handler(line, title_isr);
        pic_unmask(line);
    }
    cpu_irq_restore(flags);
    if (ok) {
        kprintf("  [kernel] interrupt connected on IRQ %u\n", line);
    }
    return ok;
}

static uint8_t STDCALL ke_disconnect_interrupt(struct kinterrupt *intr)
{
    uint32_t line = intr->level;
    if (line >= 16 || !intr->connected || connected[line] != intr) {
        return 0;
    }
    uint32_t flags = cpu_irq_save();
    pic_mask(line);
    irq_set_handler(line, NULL);
    connected[line] = NULL;
    intr->connected = 0;
    cpu_irq_restore(flags);
    return 1;
}

static uint8_t STDCALL ke_synchronize_execution(struct kinterrupt *intr,
                                                uint32_t routine,
                                                uint32_t context)
{
    uint32_t flags = cpu_irq_save();
    uint8_t old = irql;
    if (intr->irql > irql) {
        set_context_irql((uint8_t)intr->irql);
    }
    uint32_t args[1] = { context };
    uint8_t result = (uint8_t)xbox_call_title(context_fs(), routine, 1, args);
    set_context_irql(old);
    cpu_irq_restore(flags);
    return result;
}

/* ---- stalls and floating point ------------------------------------------------- */

/* Measure TSC ticks per microsecond against 8254 channel 2 (10 ms). */
static void calibrate_stall(void)
{
    if (!g_cpu.has_tsc) {
        return;
    }
    uint8_t gate = inb(0x61);
    outb(0x61, (uint8_t)((gate & 0xFC) | 0x01));
    outb(0x43, 0xB0);                   /* channel 2, mode 0, lo/hi */
    outb(0x42, 11932 & 0xFF);           /* 10 ms at 1.193182 MHz */
    outb(0x42, 11932 >> 8);
    uint64_t t0 = rdtsc();
    for (uint32_t i = 0; i < 50000000u && !(inb(0x61) & 0x20); i++) {
    }
    uint32_t ticks = (uint32_t)(rdtsc() - t0);
    outb(0x61, gate);
    tsc_per_us = ticks / 10000u ? ticks / 10000u : 1;
}

static void STDCALL ke_stall_execution_processor(uint32_t microseconds)
{
    if (!g_cpu.has_tsc) {
        for (volatile uint32_t i = 0; i < microseconds * 100u; i++) {
        }
        return;
    }
    uint64_t end = rdtsc() + (uint64_t)microseconds * tsc_per_us;
    while (rdtsc() < end) {
        __asm__ volatile("pause");
    }
}

/* Each task's x87/SSE state is already saved and restored by the
 * scheduler, so saving here only needs to keep the control word. */
struct kfloating_save { uint32_t control, status, words[6]; };

static uint32_t STDCALL ke_save_floating_point_state(struct kfloating_save *s)
{
    uint16_t cw;
    __asm__ volatile("fnstcw %0" : "=m"(cw));
    s->control = cw;
    return STATUS_SUCCESS;
}

static uint32_t STDCALL ke_restore_floating_point_state(struct kfloating_save *s)
{
    uint16_t cw = (uint16_t)s->control;
    __asm__ volatile("fldcw %0" : : "m"(cw));
    return STATUS_SUCCESS;
}

/* ---- lifetime ------------------------------------------------------------------- */

void xbox_ke_begin(void)
{
    struct rtc_time t;
    rtc_read(&t);
    int64_t days = (int64_t)days_from_civil(t.year, t.month, t.day) + 134774;
    uint64_t seconds = (uint64_t)days * 86400u + t.hour * 3600u +
                       t.minute * 60u + t.second;
    boot_time_100ns = seconds * 10000000u - ke_query_interrupt_time();

    uint8_t bus, dev, fn;
    if (!pm_timer_port && pci_find(0x10de, 0x01b2, &bus, &dev, &fn) == 0) {
        uint32_t bar = pci_read32(bus, dev, fn, PCI_BAR0);
        uint32_t base = bar & ~3u;
        if ((bar & 1u) && base && base <= UINT16_MAX - 8u) {
            uint32_t flags = cpu_irq_save();
            pm_timer_port = base + 8;
            pm_counter = inl(pm_timer_port);
            cpu_irq_restore(flags);
            timer_follow_pm_timer((uint16_t)pm_timer_port, MCPX_PM_HZ);
        }
    }

    calibrate_stall();
    irql = PASSIVE_LEVEL;
    for (unsigned i = 0; i < SCHED_TASK_COUNT; i++) {
        task_irql[i] = PASSIVE_LEVEL;
        task_irq_flags[i] = 0;
    }
    sched_set_switch_hook(switch_irql);
    dpc_count = 0;
    timer_count = 0;
    dpc_stop = false;
    kapi_event_init(&dpc_event, true);
    kapi_semaphore_init(&dpc_stopped, 0, 1);
    running = sched_create(dpc_task, NULL) == 0;
    if (!running) {
        kprintf("  [kernel] could not start the DPC task\n");
    }
}

void xbox_ke_finish(void)
{
    uint32_t flags = cpu_irq_save();
    timer_count = 0;
    dpc_count = 0;
    for (uint32_t line = 0; line < 16; line++) {
        if (connected[line]) {
            pic_mask(line);
            irq_set_handler(line, NULL);
            connected[line]->connected = 0;
            connected[line] = NULL;
        }
    }
    cpu_irq_restore(flags);
    if (running) {
        dpc_stop = true;
        kapi_event_signal(&dpc_event);
        kapi_semaphore_wait(&dpc_stopped, 1000);
        running = false;
    }
}

uint32_t xbox_ke_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 44:  return (uint32_t)hal_get_interrupt_vector;
    case 97:  return (uint32_t)ke_cancel_timer;
    case 98:  return (uint32_t)ke_connect_interrupt;
    case 100: return (uint32_t)ke_disconnect_interrupt;
    case 103: return (uint32_t)ke_get_current_irql;
    case 104: return (uint32_t)ke_get_current_thread;
    case 107: return (uint32_t)ke_initialize_dpc;
    case 110: return (uint32_t)ke_initialize_mutant;
    case 112: return (uint32_t)ke_initialize_semaphore;
    case 109: return (uint32_t)ke_initialize_interrupt;
    case 113: return (uint32_t)ke_initialize_timer_ex;
    case 119: return (uint32_t)ke_insert_queue_dpc;
    case 121: return (uint32_t)ke_is_executing_dpc;
    case 125: return (uint32_t)ke_query_interrupt_time;
    case 126: return (uint32_t)ke_query_performance_counter;
    case 127: return (uint32_t)ke_query_performance_frequency;
    case 128: return (uint32_t)ke_query_system_time;
    case 129: return (uint32_t)ke_raise_irql_to_dpc_level;
    case 131: return (uint32_t)ke_release_mutant;
    case 132: return (uint32_t)ke_release_semaphore;
    case 137: return (uint32_t)ke_remove_queue_dpc;
    case 139: return (uint32_t)ke_restore_floating_point_state;
    case 142: return (uint32_t)ke_save_floating_point_state;
    case 149: return (uint32_t)ke_set_timer;
    case 150: return (uint32_t)ke_set_timer_ex;
    case 151: return (uint32_t)ke_stall_execution_processor;
    case 153: return (uint32_t)ke_synchronize_execution;
    case 158: return (uint32_t)ke_wait_multiple;
    case 160: return (uint32_t)kf_raise_irql;
    case 161: return (uint32_t)kf_lower_irql;
    default:  return 0;
    }
}
