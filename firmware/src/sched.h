/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_SCHED_H
#define FW_SCHED_H

#include <stdbool.h>
#include <stdint.h>

#define SCHED_VECTOR 0x30

struct isr_frame;

/* Create a kernel task. It exits when its entry function returns.
 * Returns 0 on success or -1 when no stack or task slot is available. */
int sched_create(void (*entry)(void *), void *arg);

/* Task-context calls. A zero delay yields to another runnable task. */
void sched_yield(void);
void sched_sleep(uint32_t ms);

/* Start scheduling with the calling context as idle. Requires the page
 * allocator, IDT, and IRQ0 timer to be initialized. */
_Noreturn void sched_run(void);

/* IDT dispatch hook. Called with interrupts disabled after IRQ0 EOI or
 * from the software scheduling gate. Returns the frame to restore. */
struct isr_frame *sched_switch(struct isr_frame *frame, bool force);

#endif
