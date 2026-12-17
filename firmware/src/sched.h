/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_SCHED_H
#define FW_SCHED_H

#include <stdbool.h>
#include <stdint.h>

#define SCHED_VECTOR 0x30
#define SCHED_TASK_COUNT 24
#define SCHED_TITLE_PRIORITY 8
#define SCHED_KERNEL_PRIORITY 16

struct isr_frame;

/* Create a kernel task. It exits when its entry function returns.
 * Returns 0 on success or -1 when no stack or task slot is available. */
int sched_create_with_id(void (*entry)(void *), void *arg, unsigned *id);
/* Creates a task at the given priority that first runs once the creating
 * task waits or its current quantum ends (if it isn't higher priority). */
int sched_create_behind_current(void (*entry)(void *), void *arg, unsigned *id,
                                unsigned priority);
int sched_create(void (*entry)(void *), void *arg);

/* Task-context calls. A zero delay yields to another runnable task. */
void sched_yield(void);
/* Switch now if a kernel call readied a higher-priority task. */
void sched_preempt_point(void);
void sched_sleep(uint32_t ms);

/* Nesting pair that stops timer-driven task switches without disabling
 * interrupts. The running task must not sleep or block in between. */
void sched_preempt_disable(void);
void sched_preempt_enable(void);
/* Called with interrupts off on every task switch, before the new task
 * runs, to swap per-task state kept outside the scheduler. */
void sched_set_switch_hook(void (*hook)(unsigned from, unsigned to));

/* True once sched_run() has started scheduling. */
bool sched_running(void);

/* Slot number of the running task; 0 is the idle/boot context. */
unsigned sched_current_id(void);
void sched_set_priority(unsigned task, unsigned priority);
/* Keep synchronous disk work moving while ordinary title threads poll. */
void sched_set_storage_active(bool active);
void sched_disk_read_completed(void);
/* For diagnostics with interrupts disabled. NULL unless the task is blocked. */
const void *sched_wait_object(unsigned task);

enum {
    SCHED_STATE_FREE, SCHED_STATE_READY, SCHED_STATE_SLEEPING,
    SCHED_STATE_BLOCKED, SCHED_STATE_EXITED,
};
struct sched_task_info {
    int state;
    bool running, has_deadline;
    unsigned priority;
    const void *wait_object;
    uint32_t wake_at, state_since, last_run;
};
/* Snapshot of one task for diagnostics. False if id is out of range. */
bool sched_task_info(unsigned id, struct sched_task_info *info);
/* Wakes that found their waiter only through the physical address. */
unsigned sched_alias_wakes(void);

/* Blocking waits, used by the synchronisation objects in kapi.c.
 *
 * sched_block() must be called from a task (not idle, not an interrupt
 * handler) with interrupts disabled. It parks the task until another
 * context calls sched_wake() with the same object, or until timeout_ms
 * passes (SCHED_FOREVER = no timeout). Returns SCHED_WOKEN or
 * SCHED_TIMED_OUT. Interrupts are still disabled on return.
 *
 * sched_wake() makes up to max tasks blocked on object ready and returns
 * how many it woke. Call it with interrupts disabled. Woken tasks run
 * within about one timer tick. */
#define SCHED_FOREVER   UINT32_MAX
#define SCHED_WOKEN     0
#define SCHED_TIMED_OUT 1
int sched_block(const void *object, uint32_t timeout_ms);
unsigned sched_wake(const void *object, unsigned max);
/* With IRQs off, wake one waiter and return its task ID plus one, or zero. */
unsigned sched_wake_one_owner(const void *object);

/* Start scheduling with the calling context as idle. Requires the page
 * allocator, IDT, and IRQ0 timer to be initialized. */
_Noreturn void sched_run(void);

/* IDT dispatch hook. Called with interrupts disabled after IRQ0 EOI or
 * from the software scheduling gate. Returns the frame to restore. */
struct isr_frame *sched_irq_return(struct isr_frame *frame);
struct isr_frame *sched_switch(struct isr_frame *frame, bool force);

#endif
