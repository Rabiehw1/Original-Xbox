/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_TIMER_H
#define FW_TIMER_H

#include <stdint.h>

#define TIMER_HZ 1000

void timer_init(void);
uint32_t timer_ticks(void);
/* Make the tick follow a free-running counter (the ACPI PM timer). */
void timer_follow_pm_timer(uint16_t port, uint32_t hz);     /* milliseconds since timer_init */
uint64_t timer_ticks64(void);
extern volatile uint32_t fw_tick_count;
void sleep_ms(uint32_t ms);

/* Busy-wait (no HLT) for the first tick. Returns 0 if none arrives, so a
 * missing interrupt path is reported instead of hanging. */
int timer_wait_first_tick(void);

/* CPU clock in MHz, measured against the timer. 0 if no TSC. */
uint32_t timer_measure_cpu_mhz(void);

struct rtc_time {
    uint16_t year;
    uint8_t month, day, hour, minute, second;
};

void rtc_read(struct rtc_time *t);

#endif
