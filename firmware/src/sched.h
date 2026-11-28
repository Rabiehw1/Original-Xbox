/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_SCHED_H
#define FW_SCHED_H

#include <stdbool.h>
#include <stdint.h>

#define SCHED_VECTOR 0x30
#define SCHED_TASK_COUNT 16

struct isr_frame;

/* Create a kernel task. It exits when its entry function returns.
 * Returns 0 on success or -1 when no stack or task slot is available. */
int sched_create(void (*entry)(void *), void *arg);
int sched_create_slot(void (*entry)(void *), void *arg);
/* Interrupt a blocked task by slot, with interrupts disabled. */
void sched_interrupt_wait(unsigned slot);

/* Task-context calls. A zero delay yields to another runnable task. */
void sched_yield(void);
void sched_sleep(uint32_t ms);

/* Nesting pair that stops timer-driven task switches without disabling
 * interrupts. The running task must not sleep or block in between. */
void sched_preempt_disable(void);
void sched_preempt_enable(void);

/* True once sched_run() has started scheduling. */
bool sched_running(void);

/* Slot number of the running task; 0 is the idle/boot context. */
unsigned sched_current_id(void);

/* Blocking waits, used by the synchronisation objects in kapi.c.
 *
 * sched_block() must be called from a task (not idle, not an interrupt
 * handler) with interrupts disabled. It parks the task until another
 * context calls sched_wake() with the same object, or until timeout_ms
 * passes (SCHED_FOREVER = no timeout). Returns SCHED_WOKEN,
 * SCHED_TIMED_OUT, or SCHED_INTERRUPTED. Interrupts stay disabled.
 *
 * sched_wake() makes up to max tasks blocked on object ready and returns
 * how many it woke. Call it with interrupts disabled. Woken tasks run
 * within about one timer tick. */
#define SCHED_FOREVER   UINT32_MAX
#define SCHED_WOKEN     0
#define SCHED_TIMED_OUT 1
#define SCHED_INTERRUPTED 2
int sched_block(const void *object, uint32_t timeout_ms);
unsigned sched_wake(const void *object, unsigned max);

/* Start scheduling with the calling context as idle. Requires the page
 * allocator, IDT, and IRQ0 timer to be initialized. */
_Noreturn void sched_run(void);

/* IDT dispatch hook. Called with interrupts disabled after IRQ0 EOI or
 * from the software scheduling gate. Returns the frame to restore. */
struct isr_frame *sched_switch(struct isr_frame *frame, bool force);

#endif
