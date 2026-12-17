/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Single-CPU kernel task scheduler. Interrupt return and FP context layout
 * follow the Intel SDM, Vol. 2 (IRET, FXSAVE/FXRSTOR, FNSAVE/FRSTOR)
 * and Vol. 3 (Interrupt and Exception Handling).
 */
#include <stddef.h>
#include "cpu.h"
#include "idt.h"
#include "mm.h"
#include "sched.h"
#include "console.h"
#include "timer.h"
#include "wait-trace.h"
#include "xbox-thread.h"
#include "xbox-kernel.h"

#define STACK_PAGES 2
#define SLICE_MS 10
#define TITLE_STARVATION_MS (3 * SLICE_MS)
#define STORAGE_STARVATION_MS 4
#define STORAGE_FAIR_TURN_MS 3
#define KERNEL_CODE_SELECTOR 0x08
#define KERNEL_DATA_SELECTOR 0x10
#define INITIAL_EFLAGS 0x202 /* reserved bit 1 and IF */

enum task_state {
    TASK_FREE,
    TASK_READY,
    TASK_SLEEPING,
    TASK_BLOCKED,
    TASK_EXITED,
};

struct fp_state {
    _Alignas(16) uint8_t bytes[512];
};

struct task {
    enum task_state state;
    unsigned priority;
    bool storage_active;
    uint8_t io_credit_ms;
    uint8_t aged_credit_ms;
    struct isr_frame *frame;
    void *stack;
    void (*entry)(void *);
    void *arg;
    uint32_t wake_at;
    const void *wait_va;        /* TASK_BLOCKED: the address it was given */
    bool has_deadline;          /* TASK_BLOCKED: wake_at is valid */
    int wake_result;            /* SCHED_WOKEN or SCHED_TIMED_OUT */
    uint32_t state_since;       /* tick of the last state change */
    uint32_t last_run;          /* tick it was last switched to */
    bool fp_saved;
    struct fp_state fp;
    uint32_t preempt_off;       /* its preempt_off while switched out */
    unsigned behind;            /* creator it waits behind, 0 for none */
    uint32_t behind_until;      /* ...until this tick at the latest */
};

/* FXSAVE-format image with all registers clear, an empty x87 stack,
 * and the architectural default x87 control word and MXCSR. */
static const struct fp_state initial_fp = {
    .bytes = {
        [0] = 0x7f,
        [1] = 0x03,
        [24] = 0x80,
        [25] = 0x1f,
    },
};

static struct task tasks[SCHED_TASK_COUNT];
static unsigned current; /* slot zero is the boot stack and idle task */
static uint32_t slice_end;
static uint32_t accounted_at;
static bool active;
static bool resched_pending;    /* a wake made a task ready: switch soon */
static volatile uint32_t preempt_off; /* >0: no timer-driven task switch */
static unsigned alias_wakes;    /* wakes that matched through the RAM alias */

static void set_state(struct task *task, enum task_state state)
{
    task->state = state;
    task->state_since = timer_ticks();
    task->aged_credit_ms = 0;
}

/* Waits are keyed by physical address, so an object reached through the
 * contiguous-memory alias and through its identity address is one object. */
static const void *wait_key(const void *object)
{
    uint32_t physical = mm_lookup_physical((uint32_t)(uintptr_t)object);
    return physical ? (const void *)(uintptr_t)physical : object;
}

static void reschedule(void)
{
    __asm__ volatile("int %0" : : "i"(SCHED_VECTOR) : "memory");
}

static _Noreturn void task_start(void)
{
    struct task *task = &tasks[current];
    task->entry(task->arg);
    cpu_cli();
    set_state(task, TASK_EXITED);
    reschedule();
    for (;;) {
        cpu_hlt();
    }
}

static void reap_exited(void)
{
    for (unsigned i = 1; i < SCHED_TASK_COUNT; i++) {
        struct task *task = &tasks[i];
        if (i != current && task->state == TASK_EXITED) {
            mm_free_pages(task->stack, STACK_PAGES);
            set_state(task, TASK_FREE);
        }
    }
}

static int create_task(void (*entry)(void *), void *arg, unsigned *id,
                       unsigned priority, bool behind_creator);

int sched_create_with_id(void (*entry)(void *), void *arg, unsigned *id)
{
    return create_task(entry, arg, id, SCHED_KERNEL_PRIORITY, false);
}

/* A new thread of no higher priority than its creator is queued behind it,
 * as on the console (NT's KeReadyThread): the creator keeps the processor
 * until it waits or its current quantum ends, so it can store the new
 * thread's handle and hand over its data before the thread first runs. */
int sched_create_behind_current(void (*entry)(void *), void *arg, unsigned *id,
                                unsigned priority)
{
    return create_task(entry, arg, id, priority, true);
}

static int create_task(void (*entry)(void *), void *arg, unsigned *id,
                       unsigned priority, bool behind_creator)
{
    if (!entry) {
        return -1;
    }

    uint32_t flags = cpu_irq_save();
    reap_exited();
    unsigned slot = 1;
    while (slot < SCHED_TASK_COUNT && tasks[slot].state != TASK_FREE) {
        slot++;
    }
    if (slot == SCHED_TASK_COUNT) {
        cpu_irq_restore(flags);
        return -1;
    }

    void *stack = mm_alloc_kernel_pages(STACK_PAGES);
    if (!stack) {
        cpu_irq_restore(flags);
        return -1;
    }

    /* After IRET the new stack looks like a cdecl function entry. */
    uint32_t *sp = (uint32_t *)((uint8_t *)stack + STACK_PAGES * MM_PAGE_SIZE);
    *--sp = 0;
    struct isr_frame *frame = (struct isr_frame *)sp - 1;
    frame->gs = frame->fs = frame->es = frame->ds = KERNEL_DATA_SELECTOR;
    frame->eip = (uintptr_t)task_start;
    frame->cs = KERNEL_CODE_SELECTOR;
    frame->eflags = INITIAL_EFLAGS;

    struct task *task = &tasks[slot];
    task->frame = frame;
    task->stack = stack;
    task->entry = entry;
    task->arg = arg;
    task->fp_saved = false;
    task->priority = priority;
    task->behind = 0;
    if (behind_creator && active && current && priority <= tasks[current].priority) {
        uint32_t now = timer_ticks();
        task->behind = current;
        /* At least three of our quanta of wall time: ours are shorter than
         * the console's, and on the console only the creator's running time
         * uses its quantum up, not time spent preempted by interrupts and
         * kernel tasks. It ends as soon as the creator waits or sleeps. */
        task->behind_until = now + 3 * SLICE_MS;
    }
    task->storage_active = false;
    task->io_credit_ms = 0;
    task->preempt_off = 0;
    task->last_run = timer_ticks();
    set_state(task, TASK_READY);
    if (id) {
        *id = slot;
    }
    cpu_irq_restore(flags);
    return 0;
}

int sched_create(void (*entry)(void *), void *arg)
{
    return sched_create_with_id(entry, arg, NULL);
}

void sched_yield(void)
{
    reschedule();
}

void sched_sleep(uint32_t ms)
{
    if (!ms) {
        sched_yield();
        return;
    }
    if (!active) {
        sleep_ms(ms);
        return;
    }

    /* Limit each deadline to half the wraparound interval. */
    do {
        uint32_t delay = ms > INT32_MAX ? INT32_MAX : ms;
        uint32_t flags = cpu_irq_save();
        tasks[current].wake_at = timer_ticks() + delay;
        set_state(&tasks[current], TASK_SLEEPING);
        reschedule();
        cpu_irq_restore(flags);
        ms -= delay;
    } while (ms);
}

static void (*switch_hook)(unsigned from, unsigned to);

void sched_set_switch_hook(void (*hook)(unsigned from, unsigned to))
{
    switch_hook = hook;
}

void sched_preempt_disable(void)
{
    uint32_t flags = cpu_irq_save();
    preempt_off++;
    cpu_irq_restore(flags);
}

void sched_preempt_enable(void)
{
    uint32_t flags = cpu_irq_save();
    if (preempt_off) {
        preempt_off--;
    }
    cpu_irq_restore(flags);
}

bool sched_running(void)
{
    return active;
}

unsigned sched_current_id(void)
{
    return current;
}

const void *sched_wait_object(unsigned task)
{
    return task < SCHED_TASK_COUNT && tasks[task].state == TASK_BLOCKED ?
           tasks[task].wait_va : NULL;
}

bool sched_task_info(unsigned id, struct sched_task_info *info)
{
    if (id >= SCHED_TASK_COUNT) {
        return false;
    }
    uint32_t flags = cpu_irq_save();
    const struct task *task = &tasks[id];
    *info = (struct sched_task_info){
        .state = task->state == TASK_FREE ? SCHED_STATE_FREE :
                 task->state == TASK_READY ? SCHED_STATE_READY :
                 task->state == TASK_SLEEPING ? SCHED_STATE_SLEEPING :
                 task->state == TASK_BLOCKED ? SCHED_STATE_BLOCKED :
                 SCHED_STATE_EXITED,
        .running = id == current,
        .priority = task->priority,
        .wait_object = task->state == TASK_BLOCKED ? task->wait_va : NULL,
        .has_deadline = task->has_deadline,
        .wake_at = task->wake_at,
        .state_since = task->state_since,
        .last_run = task->last_run,
    };
    cpu_irq_restore(flags);
    return true;
}

unsigned sched_alias_wakes(void)
{
    return alias_wakes;
}

void sched_set_priority(unsigned task, unsigned priority)
{
    uint32_t flags = cpu_irq_save();
    if (task && task < SCHED_TASK_COUNT && tasks[task].priority != priority) {
        tasks[task].priority = priority;
        resched_pending = true;
    }
    cpu_irq_restore(flags);
}

void sched_set_storage_active(bool active_storage)
{
    uint32_t flags = cpu_irq_save();
    tasks[current].storage_active = active_storage;
    resched_pending = true;
    cpu_irq_restore(flags);
}

static void charge_runtime(uint32_t now)
{
    uint32_t elapsed = now - accounted_at;
    accounted_at = now;
    struct task *task = &tasks[current];
    task->io_credit_ms = task->io_credit_ms > elapsed ? task->io_credit_ms - elapsed : 0;
    task->aged_credit_ms = task->aged_credit_ms > elapsed ? task->aged_credit_ms - elapsed : 0;
}

/* Read completion is synchronous: the caller must run again to consume
 * the data or submit the next transfer. Give it one normal guest quantum
 * at the existing storage priority, shared with other threads at that
 * priority. Time spent blocked or preempted must not consume the quantum. */
void sched_disk_read_completed(void)
{
    uint32_t flags = cpu_irq_save();
    charge_runtime(timer_ticks());
    tasks[current].io_credit_ms = SLICE_MS;
    cpu_irq_restore(flags);
}

static unsigned task_rank(const struct task *task)
{
    unsigned priority = task->priority;
    if (task->aged_credit_ms && priority < SCHED_KERNEL_PRIORITY) {
        return 2 * SCHED_KERNEL_PRIORITY - 1;
    }
    if ((task->storage_active || task->io_credit_ms) &&
        priority < SCHED_KERNEL_PRIORITY - 1) {
        priority = SCHED_KERNEL_PRIORITY - 1;
    }
    return 2 * priority;
}

/* A kernel call that readies a thread of higher priority than its caller
 * (a resumed thread, a set event, a released semaphore) switches to it
 * before the call returns, as on the console; the caller keeps its place
 * among threads of its own priority. Interrupts already preempt at the
 * next return from an interrupt; a title that wakes a thread and then
 * suspends or re-blocks it without any interrupt in between must not
 * keep that thread from ever running. Nothing switches while the caller
 * has preemption off (raised IRQL). */
void sched_preempt_point(void)
{
    uint32_t flags = cpu_irq_save();
    bool higher = false;
    if (active && current && resched_pending && !preempt_off &&
        tasks[current].state == TASK_READY) {
        unsigned mine = task_rank(&tasks[current]);
        uint32_t now = timer_ticks();
        for (unsigned i = 1; i < SCHED_TASK_COUNT && !higher; i++) {
            const struct task *task = &tasks[i];
            if (i == current || task->state != TASK_READY ||
                (xbox_thread_suspended(i) && xbox_in_title_image(task->frame->eip))) {
                continue;
            }
            if (task->behind && tasks[task->behind].state == TASK_READY &&
                (int32_t)(now - task->behind_until) < 0) {
                continue;
            }
            higher = task_rank(task) > mine;
        }
    }
    if (higher) {
        reschedule();
    }
    cpu_irq_restore(flags);
}

int sched_block(const void *object, uint32_t timeout_ms)
{
    struct task *task = &tasks[current];

    if (!active || current == 0) {
        return SCHED_TIMED_OUT; /* the idle context must never block */
    }
    task->has_deadline = timeout_ms != SCHED_FOREVER;
    if (timeout_ms > INT32_MAX) {
        timeout_ms = INT32_MAX; /* keep deadlines within half a wrap */
    }
    task->wait_va = object;
    task->wake_at = timer_ticks() + timeout_ms;
    task->wake_result = SCHED_TIMED_OUT;
    wait_trace(WT_BLOCK, object, task->has_deadline ? timeout_ms : SCHED_FOREVER, 0);
    set_state(task, TASK_BLOCKED);
    reschedule();
    wait_trace(WT_RESUME, object, (uint32_t)task->wake_result, 0);
    return task->wake_result;
}

static unsigned wake_tasks(const void *object, unsigned max, uint32_t *woken_mask)
{
    unsigned woken = 0;
    uint32_t mask = 0;
    const void *key = wait_key(object);

    for (unsigned i = 1; i < SCHED_TASK_COUNT && woken < max; i++) {
        struct task *task = &tasks[i];
        if (task->state == TASK_BLOCKED && wait_key(task->wait_va) == key) {
            if (task->wait_va != object) {
                alias_wakes++;
            }
            task->wake_result = SCHED_WOKEN;
            set_state(task, TASK_READY);
            wait_trace(WT_READY, object, i, 0);
            mask |= 1u << i;
            woken++;
        }
    }
    wait_trace(WT_WAKE, object, mask, max);
    if (woken) {
        resched_pending = true;
    }
    if (woken_mask) {
        *woken_mask = mask;
    }
    return woken;
}

unsigned sched_wake(const void *object, unsigned max)
{
    return wake_tasks(object, max, NULL);
}

unsigned sched_wake_one_owner(const void *object)
{
    uint32_t mask;
    wake_tasks(object, 1, &mask);
    return mask ? (unsigned)__builtin_ctz(mask) + 1 : 0;
}

static void switch_fp(struct task *from, struct task *to)
{
    if (g_cpu.has_fxsr) {
        __asm__ volatile("fxsave %0" : "=m"(from->fp));
        const struct fp_state *fp = to->fp_saved ? &to->fp : &initial_fp;
        __asm__ volatile("fxrstor %0" : : "m"(*fp));
    } else {
        __asm__ volatile("fnsave %0" : "=m"(from->fp));
        if (to->fp_saved) {
            __asm__ volatile("frstor %0" : : "m"(to->fp));
        }
    }
    from->fp_saved = true;
}

struct isr_frame *sched_irq_return(struct isr_frame *frame)
{
    return resched_pending ? sched_switch(frame, false) : frame;
}

struct isr_frame *sched_switch(struct isr_frame *frame, bool force)
{
    if (!active) {
        return frame;
    }

    uint32_t now = timer_ticks();
    charge_runtime(now);
    if (!force && preempt_off) {
        return frame;
    }

    bool parked = xbox_thread_suspended(current) && xbox_in_title_image(frame->eip);
    bool keep_slice = !parked && !force && !resched_pending && current &&
                      (int32_t)(now - slice_end) < 0;
    resched_pending = false;

    reap_exited();
    unsigned next = keep_slice ? current : 0;
    bool grant_quantum = false;
    /* A stream of synchronous reads can renew its boost on every call.
     * Give runnable title workers shorter, earlier turns during the stream. */
    bool streaming = tasks[current].io_credit_ms || tasks[current].storage_active;
    uint32_t starvation_ms = streaming ? STORAGE_STARVATION_MS : TITLE_STARVATION_MS;
    uint32_t oldest_wait = 0;
    for (unsigned offset = 1; offset <= SCHED_TASK_COUNT; offset++) {
        unsigned i = (current + offset) % SCHED_TASK_COUNT;
        if (!i) {
            continue;
        }
        struct task *task = &tasks[i];
        if (!preempt_off && i != current &&
            xbox_threads_reboot_checkpoint(i, task->frame,
                task->state == TASK_SLEEPING || task->state == TASK_BLOCKED)) {
            set_state(task, TASK_READY);
        }
        if (task->state == TASK_SLEEPING && (int32_t)(now - task->wake_at) >= 0) {
            set_state(task, TASK_READY);
        }
        if (task->state == TASK_BLOCKED && task->has_deadline &&
            (int32_t)(now - task->wake_at) >= 0) {
            wait_trace(WT_TIMEOUT, task->wait_va, i, 0);
            task->wake_result = SCHED_TIMED_OUT;
            set_state(task, TASK_READY);
        }
        if (task->state != TASK_READY || (keep_slice && i == current)) {
            continue;
        }
        if (i == current ? parked : xbox_thread_suspended(i) &&
                                           xbox_in_title_image(task->frame->eip)) {
            continue;
        }
        if (task->behind) {
            const struct task *creator = &tasks[task->behind];
            if (creator->state == TASK_READY &&
                (int32_t)(now - task->behind_until) < 0) {
                continue;   /* its creator still has the rest of its quantum */
            }
            task->behind = 0;
        }
        uint32_t since_ready = now - task->state_since;
        uint32_t since_run = now - task->last_run;
        uint32_t waited = since_ready < since_run ? since_ready : since_run;
        bool starved = i != current && task->priority < SCHED_KERNEL_PRIORITY &&
                       waited >= starvation_ms;
        /* Charge only the worker's CPU time. A firmware interrupt task
         * may preempt it before it has run for even one tick. */
        unsigned rank = starved ? 2 * SCHED_KERNEL_PRIORITY - 1 : task_rank(task);
        unsigned best = grant_quantum ? 2 * SCHED_KERNEL_PRIORITY - 1 : task_rank(&tasks[next]);
        if (!next || rank > best || (starved && rank == best &&
                                    next != current && waited > oldest_wait)) {
            next = i;
            grant_quantum = starved && !task->aged_credit_ms;
            oldest_wait = waited;
        }
    }

    if (!keep_slice || next != current) {
        slice_end = now + SLICE_MS;
    }
    if (grant_quantum) {
        tasks[next].aged_credit_ms = streaming ? STORAGE_FAIR_TURN_MS : SLICE_MS;
    }
    if (next == current) {
        return frame;
    }

    tasks[current].frame = frame;
    tasks[current].last_run = now;
    tasks[next].last_run = now;
    switch_fp(&tasks[current], &tasks[next]);
    /* Preemption state and the hook's state (the title IRQL) belong to the
     * task: one that blocks at DISPATCH_LEVEL must not leave the others
     * unpreemptible, or a woken task can wait behind the idle loop forever. */
    if (preempt_off && tasks[current].state == TASK_BLOCKED) {
        static unsigned reported;
        if (reported < 8) {
            reported++;
            kprintf("  [sched] task %u blocked on %08x with preemption off (%u)\n",
                    current, (uint32_t)(uintptr_t)tasks[current].wait_va, preempt_off);
        }
    }
    tasks[current].preempt_off = preempt_off;
    preempt_off = tasks[next].preempt_off;
    if (switch_hook) {
        switch_hook(current, next);
    }
    current = next;
    return tasks[next].frame;
}

_Noreturn void sched_run(void)
{
    cpu_cli();
    active = true;
    reschedule();
    for (;;) {
        __asm__ volatile("sti; hlt" : : : "memory");
    }
}
