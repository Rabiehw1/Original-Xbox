/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Native kernel API: timing, synchronisation objects and memory.
 *
 * Every object is a plain struct guarded by disabling interrupts, which
 * is enough on a single CPU. Waiting uses the scheduler's sched_block /
 * sched_wake, keyed by the object's address. Semaphore releases hand a
 * unit directly to each waiter they wake.
 * Original design, written from general operating-systems practice; it
 * does not follow any Microsoft API.
 */
#include "kapi.h"

#include "cpu.h"
#include "kheap.h"
#include "sched.h"
#include "timer.h"

uint32_t kapi_ticks_ms(void)
{
    return timer_ticks();
}

void kapi_delay_ms(uint32_t ms)
{
    sched_sleep(ms);
}

enum wake_action { RECHECK_SIGNAL, GRANT_ON_WAKE };

/* A release may grant the waiting task a unit directly. Other wakes
 * require trying the object again. Called and returns with IRQs off. */
static bool wait_for(bool (*try_take)(void *), void *object,
                     uint32_t timeout_ms, enum wake_action action)
{
    uint32_t start = timer_ticks();

    for (;;) {
        if (try_take(object)) {
            return true;
        }
        if (timeout_ms == 0) {
            return false;
        }

        uint32_t remaining = KAPI_WAIT_FOREVER;
        if (timeout_ms != KAPI_WAIT_FOREVER) {
            uint32_t elapsed = timer_ticks() - start;
            if (elapsed >= timeout_ms) {
                return false;
            }
            remaining = timeout_ms - elapsed;
        }

        if (sched_running() && sched_current_id() != 0) {
            if (sched_block(object, remaining) == SCHED_WOKEN && action == GRANT_ON_WAKE) {
                return true;
            }
        } else {
            /* Early boot or idle context: let one tick pass. */
            cpu_sti();
            cpu_hlt();
            cpu_cli();
        }
    }
}

/* ---- events ------------------------------------------------------------- */

void kapi_event_init(struct kapi_event *event, bool auto_reset)
{
    uint32_t flags = cpu_irq_save();
    event->signaled = 0;
    event->auto_reset = auto_reset;
    cpu_irq_restore(flags);
}

static bool event_try(void *object)
{
    struct kapi_event *event = object;
    if (!event->signaled) {
        return false;
    }
    if (event->auto_reset) {
        event->signaled = 0;
    }
    return true;
}

void kapi_event_signal(struct kapi_event *event)
{
    uint32_t flags = cpu_irq_save();
    event->signaled = 1;
    sched_wake(event, event->auto_reset ? 1 : UINT32_MAX);
    cpu_irq_restore(flags);
}

void kapi_event_reset(struct kapi_event *event)
{
    uint32_t flags = cpu_irq_save();
    event->signaled = 0;
    cpu_irq_restore(flags);
}

bool kapi_event_wait(struct kapi_event *event, uint32_t timeout_ms)
{
    uint32_t flags = cpu_irq_save();
    bool ok = wait_for(event_try, event, timeout_ms, RECHECK_SIGNAL);
    cpu_irq_restore(flags);
    return ok;
}

/* ---- mutexes ------------------------------------------------------------ */

static bool mutex_try(void *object)
{
    struct kapi_mutex *mutex = object;
    uint32_t me = sched_current_id() + 1;

    if (mutex->owner == 0) {
        mutex->owner = me;
        mutex->depth = 1;
        return true;
    }
    if (mutex->owner == me) {
        mutex->depth++;
        return true;
    }
    return false;
}

bool kapi_mutex_lock(struct kapi_mutex *mutex, uint32_t timeout_ms)
{
    uint32_t flags = cpu_irq_save();
    bool ok = wait_for(mutex_try, mutex, timeout_ms, RECHECK_SIGNAL);
    cpu_irq_restore(flags);
    return ok;
}

bool kapi_mutex_unlock(struct kapi_mutex *mutex)
{
    uint32_t flags = cpu_irq_save();
    bool ok = false;

    if (mutex->owner == sched_current_id() + 1 && mutex->depth > 0) {
        ok = true;
        if (--mutex->depth == 0) {
            mutex->owner = 0;
            sched_wake(mutex, 1);
        }
    }
    cpu_irq_restore(flags);
    return ok;
}

/* ---- semaphores --------------------------------------------------------- */

void kapi_semaphore_init(struct kapi_semaphore *sem, uint32_t initial,
                         uint32_t max)
{
    uint32_t flags = cpu_irq_save();
    sem->max = max ? max : 1;
    sem->count = initial > sem->max ? sem->max : initial;
    cpu_irq_restore(flags);
}

static bool semaphore_try(void *object)
{
    struct kapi_semaphore *sem = object;
    if (sem->count == 0) {
        return false;
    }
    sem->count--;
    return true;
}

bool kapi_semaphore_wait(struct kapi_semaphore *sem, uint32_t timeout_ms)
{
    uint32_t flags = cpu_irq_save();
    bool ok = wait_for(semaphore_try, sem, timeout_ms, GRANT_ON_WAKE);
    cpu_irq_restore(flags);
    return ok;
}

bool kapi_semaphore_release(struct kapi_semaphore *sem, uint32_t count)
{
    uint32_t flags = cpu_irq_save();
    bool ok = count > 0 && count <= sem->max - sem->count;

    if (ok) {
        /* Grants to already blocked tasks are consumed before release
         * returns. A second release sees only unclaimed units. */
        sem->count += count - sched_wake(sem, count);
    }
    cpu_irq_restore(flags);
    return ok;
}

/* ---- memory ------------------------------------------------------------- */

void *kapi_alloc(size_t size)
{
    return kmalloc(size);
}

void *kapi_alloc_zeroed(size_t size)
{
    return kzalloc(size);
}

void kapi_free(void *ptr)
{
    kfree(ptr);
}
