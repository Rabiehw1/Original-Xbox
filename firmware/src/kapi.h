/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_KAPI_H
#define FW_KAPI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Native firmware API for linked titles and drivers.
 *
 * Timing: elapsed intervals use unsigned subtraction so that the 32-bit
 * millisecond counter can wrap.
 *
 * Waiting: every wait takes a timeout in milliseconds. 0 checks without
 * waiting; KAPI_WAIT_FOREVER never times out. Waits made by a task block
 * it in the scheduler (no polling). Before the scheduler starts, waits
 * fall back to halting until the next timer tick and checking again.
 * Do not wait from an interrupt handler. */

#define KAPI_WAIT_FOREVER UINT32_MAX

uint32_t kapi_ticks_ms(void);
/* Suspend the running task for ms ticks. Zero yields to another task. */
void kapi_delay_ms(uint32_t ms);

/* ---- events --------------------------------------------------------------
 * A zero-initialised event is manual-reset: once signalled it stays
 * signalled, releasing every waiter, until reset. An auto-reset event
 * (kapi_event_init(e, true)) releases one waiter per signal and clears
 * itself as that waiter returns. Signalling publishes the signaller's
 * earlier writes to the task that wakes. Signal and reset are safe from
 * interrupt handlers. */
struct kapi_event {
    uint32_t signaled;
    uint32_t auto_reset;
};

void kapi_event_init(struct kapi_event *event, bool auto_reset);
void kapi_event_signal(struct kapi_event *event);
void kapi_event_reset(struct kapi_event *event);
bool kapi_event_wait(struct kapi_event *event, uint32_t timeout_ms);

/* ---- mutexes -------------------------------------------------------------
 * Zero-initialised = unlocked. Recursive: the owner may lock again and
 * must unlock as many times. Only the owner can unlock; unlock returns
 * false otherwise. Tasks only (not interrupt handlers or the idle loop). */
struct kapi_mutex {
    uint32_t owner;     /* task slot + 1, 0 = free */
    uint32_t depth;
};

bool kapi_mutex_lock(struct kapi_mutex *mutex, uint32_t timeout_ms);
bool kapi_mutex_unlock(struct kapi_mutex *mutex);

/* ---- semaphores ----------------------------------------------------------
 * Counting semaphore with a maximum. Wait takes one unit; release adds
 * count units and fails (adding nothing) if that would pass the maximum.
 * Release is safe from interrupt handlers. */
struct kapi_semaphore {
    uint32_t count;
    uint32_t max;
};

void kapi_semaphore_init(struct kapi_semaphore *sem, uint32_t initial,
                         uint32_t max);
bool kapi_semaphore_wait(struct kapi_semaphore *sem, uint32_t timeout_ms);
bool kapi_semaphore_release(struct kapi_semaphore *sem, uint32_t count);

/* ---- memory --------------------------------------------------------------
 * General-purpose kernel heap (see kheap.h). Blocks are 16-byte aligned;
 * kapi_alloc_zeroed clears the block. Free with kapi_free. */
void *kapi_alloc(size_t size);
void *kapi_alloc_zeroed(size_t size);
void kapi_free(void *ptr);

#endif
