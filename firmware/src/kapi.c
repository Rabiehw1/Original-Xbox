/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "kapi.h"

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

void kapi_event_signal(struct kapi_event *event)
{
    __atomic_store_n(&event->signaled, 1, __ATOMIC_RELEASE);
}

void kapi_event_reset(struct kapi_event *event)
{
    __atomic_store_n(&event->signaled, 0, __ATOMIC_RELAXED);
}

bool kapi_event_wait(struct kapi_event *event, uint32_t timeout_ms)
{
    uint32_t start = kapi_ticks_ms();

    while (!__atomic_load_n(&event->signaled, __ATOMIC_ACQUIRE)) {
        if (timeout_ms != KAPI_WAIT_FOREVER &&
            kapi_ticks_ms() - start >= timeout_ms) {
            return false;
        }
        sched_sleep(1);
    }
    return true;
}
