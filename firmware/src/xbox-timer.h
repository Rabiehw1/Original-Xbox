/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_TIMER_H
#define FW_XBOX_TIMER_H

#include <stdint.h>

struct list_entry { uint32_t flink, blink; };

struct dispatcher_header {
    uint8_t type, absolute, size, inserted;
    int32_t signal_state;
    struct list_entry wait_list;
};

struct ktimer {
    struct dispatcher_header header;
    uint32_t due_low, due_high;
    struct list_entry list;
    struct kdpc *dpc;
    int32_t period;
};

void __attribute__((stdcall)) ke_initialize_timer_ex(struct ktimer *timer, uint32_t type);
uint8_t __attribute__((stdcall)) ke_set_timer_ex(struct ktimer *timer, uint32_t due_low,
    int32_t due_high, int32_t period, struct kdpc *dpc);
uint8_t __attribute__((stdcall)) ke_cancel_timer(struct ktimer *timer);
int64_t xbox_timer_remaining(const struct ktimer *timer);

#endif
