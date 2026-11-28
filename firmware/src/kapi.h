/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_KAPI_H
#define FW_KAPI_H

#include <stdbool.h>
#include <stdint.h>

/* Native firmware API for linked titles. Elapsed intervals use unsigned
 * subtraction so that the 32-bit millisecond counter can wrap. */
uint32_t kapi_ticks_ms(void);
/* Suspend the running task for ms ticks. Zero yields to another task. */
void kapi_delay_ms(uint32_t ms);

struct kapi_event {
    uint32_t signaled;
};

#define KAPI_WAIT_FOREVER UINT32_MAX

/* Zero-initialize an event before sharing it. A signal remains visible
 * until reset and publishes writes made by the signaling task. */
void kapi_event_signal(struct kapi_event *event);
void kapi_event_reset(struct kapi_event *event);

/* Zero timeout checks immediately. A blocking wait must be made by a
 * running task with interrupts enabled. */
bool kapi_event_wait(struct kapi_event *event, uint32_t timeout_ms);

#endif
