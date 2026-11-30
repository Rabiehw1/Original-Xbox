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
#include "timer.h"

#define STACK_PAGES 2
#define SLICE_MS 10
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
    struct isr_frame *frame;
    void *stack;
    void (*entry)(void *);
    void *arg;
    uint32_t wake_at;
    const void *wait_object;    /* TASK_BLOCKED: what it waits for */
    bool has_deadline;          /* TASK_BLOCKED: wake_at is valid */
    int wake_result;            /* SCHED_WOKEN or SCHED_TIMED_OUT */
    bool fp_saved;
    struct fp_state fp;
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
static bool active;
static bool resched_pending;    /* a wake made a task ready: switch soon */
static volatile uint32_t preempt_off; /* >0: no timer-driven task switch */

static void reschedule(void)
{
    __asm__ volatile("int %0" : : "i"(SCHED_VECTOR) : "memory");
}

static _Noreturn void task_start(void)
{
    struct task *task = &tasks[current];
    task->entry(task->arg);
    cpu_cli();
    task->state = TASK_EXITED;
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
            task->state = TASK_FREE;
        }
    }
}

int sched_create_with_id(void (*entry)(void *), void *arg, unsigned *id)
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

    void *stack = mm_alloc_pages(STACK_PAGES);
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
    task->priority = SCHED_KERNEL_PRIORITY;
    task->state = TASK_READY;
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
        tasks[current].state = TASK_SLEEPING;
        reschedule();
        cpu_irq_restore(flags);
        ms -= delay;
    } while (ms);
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
           tasks[task].wait_object : NULL;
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
    task->wait_object = object;
    task->wake_at = timer_ticks() + timeout_ms;
    task->wake_result = SCHED_TIMED_OUT;
    task->state = TASK_BLOCKED;
    reschedule();
    return task->wake_result;
}

unsigned sched_wake(const void *object, unsigned max)
{
    unsigned woken = 0;

    for (unsigned i = 1; i < SCHED_TASK_COUNT && woken < max; i++) {
        struct task *task = &tasks[i];
        if (task->state == TASK_BLOCKED && task->wait_object == object) {
            task->wait_object = 0;
            task->wake_result = SCHED_WOKEN;
            task->state = TASK_READY;
            woken++;
        }
    }
    if (woken) {
        resched_pending = true;
    }
    return woken;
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

struct isr_frame *sched_switch(struct isr_frame *frame, bool force)
{
    if (!active) {
        return frame;
    }

    if (!force && preempt_off) {
        return frame;
    }

    uint32_t now = timer_ticks();
    bool keep_slice = !force && !resched_pending && current &&
                      (int32_t)(now - slice_end) < 0;
    resched_pending = false;

    reap_exited();
    unsigned next = keep_slice ? current : 0;
    for (unsigned offset = 1; offset <= SCHED_TASK_COUNT; offset++) {
        unsigned i = (current + offset) % SCHED_TASK_COUNT;
        if (!i) {
            continue;
        }
        struct task *task = &tasks[i];
        if (task->state == TASK_SLEEPING && (int32_t)(now - task->wake_at) >= 0) {
            task->state = TASK_READY;
        }
        if (task->state == TASK_BLOCKED && task->has_deadline &&
            (int32_t)(now - task->wake_at) >= 0) {
            task->wait_object = 0;
            task->wake_result = SCHED_TIMED_OUT;
            task->state = TASK_READY;
        }
        if (task->state == TASK_READY &&
            (!next || task->priority > tasks[next].priority)) {
            next = i;
        }
    }

    if (!keep_slice || next != current) {
        slice_end = now + SLICE_MS;
    }
    if (next == current) {
        return frame;
    }

    tasks[current].frame = frame;
    switch_fp(&tasks[current], &tasks[next]);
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
