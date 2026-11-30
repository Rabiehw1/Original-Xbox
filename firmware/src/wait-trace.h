/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_WAIT_TRACE_H
#define FW_WAIT_TRACE_H

#include <stdint.h>

/* Wait and wake trace, to find lost wake-ups.
 *
 * Every block, wake, timeout and resume in the scheduler, and every
 * signal-state change made by the synchronisation exports, goes into a
 * ring buffer. wait_trace_report() prints each blocked task with how long
 * it has waited and flags any signal or wake on its object after it
 * blocked: a signal the waiter never saw. */

enum wait_trace_op {
    WT_BLOCK = 1, /* a: timeout ms (SCHED_FOREVER = none) */
    WT_WAKE,      /* a: tasks woken (bit mask), b: max to wake */
    WT_READY,     /* a: woken task; signal made it ready */
    WT_TIMEOUT,   /* a: task; deadline made it ready */
    WT_RESUME,    /* a: SCHED_WOKEN or SCHED_TIMED_OUT */
    WT_SIGNAL,    /* a: state after, b: ordinal | woken << 16 */
    WT_RESET,     /* a: state before, b: ordinal */
    WT_DONE,      /* a: status returned to the title, b: ordinal */
};

/* Interrupt-safe. */
void wait_trace(enum wait_trace_op op, const void *object, uint32_t a,
                uint32_t b);

/* Polled waits (the multi-object waits sleep and re-check instead of
 * blocking): register the objects so the report covers them too. */
void wait_trace_poll_begin(const void *const *objects, uint32_t count,
                           uint32_t ordinal);
void wait_trace_poll_end(void);

/* Print blocked tasks and lost wake-up suspects. Task context. */
void wait_trace_report(void);

#endif
