/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * System timer and real-time clock.
 *
 * - 8254 PIT channel 0 in mode 2 (rate generator) drives IRQ0 at TIMER_HZ.
 *   Written from the Intel 8254 Programmable Interval Timer datasheet
 *   (control word format, counter loading).
 * - MC146818-compatible RTC at ports 0x70/0x71. Written from the Motorola
 *   MC146818 datasheet (register map, update-in-progress flag, BCD mode).
 */
#include <stdint.h>
#include <stdbool.h>

#include "cpu.h"
#include "idt.h"
#include "io.h"
#include "pic.h"
#include "timer.h"
#include "wait-probe.h"
#include "xbox-kernel.h"
#include "xbox-calltrace.h"

/* Input clock of the PC-compatible 8254 as emulated. The real console's
 * clock should be measured on hardware before relying on this value. */
#define PIT_INPUT_HZ 1193182u

#define PIT_CH0  0x40
#define PIT_CMD  0x43
#define PIT_CH0_MODE2_LOHI 0x34  /* channel 0, lo/hi byte, mode 2, binary */

volatile uint32_t fw_tick_count;
static uint32_t tick_high;

/* The tick follows the MCPX ACPI power-management timer once the kernel
 * has found it: under load an emulator delivers fewer IRQ0s than 1000 a
 * second, and counting interrupts made KeTickCount and the interrupt time
 * fall up to 40% behind KeQueryPerformanceCounter, which reads the same
 * ACPI timer. Each interrupt now adds the whole milliseconds that timer
 * says have passed (none if the interrupt came early). */
static uint16_t pm_port;
static uint32_t pm_last, pm_rem, pm_hz;

static void advance_ticks(uint32_t ms)
{
    uint32_t before = fw_tick_count;
    fw_tick_count = before + ms;
    if (fw_tick_count < before) {
        tick_high++;
    }
}

void timer_follow_pm_timer(uint16_t port, uint32_t hz)
{
    uint32_t flags = cpu_irq_save();
    pm_port = port;
    pm_hz = hz;
    pm_last = inl(port);
    pm_rem = 0;
    cpu_irq_restore(flags);
}

static void timer_irq(struct isr_frame *f)
{
    if (pm_port) {
        uint32_t now = inl(pm_port);
        uint32_t delta = now - pm_last;
        pm_last = now;
        uint32_t per_ms = pm_hz / TIMER_HZ;
        uint32_t ms = 0;
        if (delta > pm_hz * 60u) {
            ms = 1;                 /* a jump of over a minute: ignore it */
        } else {
            pm_rem += delta;
            ms = pm_rem / per_ms;
            pm_rem -= ms * per_ms;
        }
        advance_ticks(ms);
    } else {
        advance_ticks(1);
    }
    xbox_trace_sample(f);
    wait_probe_tick(f);
    xbox_ke_tick();
}

void timer_init(void)
{
    uint16_t divisor = (PIT_INPUT_HZ + TIMER_HZ / 2) / TIMER_HZ;

    outb(PIT_CMD, PIT_CH0_MODE2_LOHI);
    outb(PIT_CH0, divisor & 0xFF);
    outb(PIT_CH0, divisor >> 8);

    irq_set_handler(0, timer_irq);
    pic_unmask(0);
}

uint32_t timer_ticks(void)
{
    return fw_tick_count;
}

uint64_t timer_ticks64(void)
{
    uint32_t flags = cpu_irq_save();
    uint64_t ticks = ((uint64_t)tick_high << 32) | fw_tick_count;
    cpu_irq_restore(flags);
    return ticks;
}

void sleep_ms(uint32_t ms)
{
    uint32_t start = fw_tick_count;
    while ((uint32_t)(fw_tick_count - start) < ms) {
        cpu_hlt();
    }
}

int timer_wait_first_tick(void)
{
    uint32_t start = fw_tick_count;
    for (uint32_t i = 0; i < 200000000u; i++) {
        if (fw_tick_count != start) {
            return 1;
        }
        __asm__ volatile("pause");
    }
    return 0;
}

static uint32_t measured_tsc_per_ms;

uint32_t timer_tsc_per_ms(void)
{
    return __atomic_load_n(&measured_tsc_per_ms, __ATOMIC_RELAXED);
}

uint32_t timer_measure_cpu_mhz(void)
{
    if (!g_cpu.has_tsc) {
        return 0;
    }

    /* Line up with a tick edge, then count TSC cycles over 100 ms. */
    uint32_t t = fw_tick_count;
    while (fw_tick_count == t) {
        cpu_hlt();
    }
    uint64_t start = rdtsc();
    sleep_ms(100);
    /* 100 ms fits in 32 bits for any clock under ~42 GHz, and avoids
     * needing a 64-bit division helper. */
    uint32_t cycles = (uint32_t)(rdtsc() - start);

    __atomic_store_n(&measured_tsc_per_ms, cycles / 100u, __ATOMIC_RELAXED);
    return cycles / 100000u;
}

/* ---- RTC ---------------------------------------------------------------- */

#define CMOS_INDEX 0x70
#define CMOS_DATA  0x71
#define RTC_SEC    0x00
#define RTC_MIN    0x02
#define RTC_HOUR   0x04
#define RTC_DAY    0x07
#define RTC_MONTH  0x08
#define RTC_YEAR   0x09
#define RTC_REG_A  0x0A
#define RTC_REG_B  0x0B
#define RTC_A_UIP  0x80
#define RTC_B_24H  0x02
#define RTC_B_BIN  0x04

static uint8_t cmos_read(uint8_t reg)
{
    outb(CMOS_INDEX, reg);
    return inb(CMOS_DATA);
}

static uint8_t bcd_to_bin(uint8_t v)
{
    return (v & 0x0F) + (v >> 4) * 10;
}

static bool rtc_read_raw(struct rtc_time *t)
{
    unsigned polls = 100000;
    while (cmos_read(RTC_REG_A) & RTC_A_UIP) {
        if (--polls == 0) {
            return false;
        }
    }
    t->second = cmos_read(RTC_SEC);
    t->minute = cmos_read(RTC_MIN);
    t->hour = cmos_read(RTC_HOUR);
    t->day = cmos_read(RTC_DAY);
    t->month = cmos_read(RTC_MONTH);
    t->year = cmos_read(RTC_YEAR);
    return true;
}

void rtc_read(struct rtc_time *t)
{
    struct rtc_time a, b;

    bool stable = false;
    if (rtc_read_raw(&a)) {
        for (unsigned attempt = 0; attempt < 5; attempt++) {
            b = a;
            if (!rtc_read_raw(&a)) {
                break;
            }
            if (a.second == b.second && a.minute == b.minute &&
                a.hour == b.hour && a.day == b.day && a.month == b.month &&
                a.year == b.year) {
                stable = true;
                break;
            }
        }
    }
    if (!stable) {
        *t = (struct rtc_time){ .year = 2000, .month = 1, .day = 1 };
        return;
    }

    uint8_t regb = cmos_read(RTC_REG_B);
    if (!(regb & RTC_B_BIN)) {
        int pm = a.hour & 0x80;
        a.second = bcd_to_bin(a.second);
        a.minute = bcd_to_bin(a.minute);
        a.hour = bcd_to_bin(a.hour & 0x7F) | pm;
        a.day = bcd_to_bin(a.day);
        a.month = bcd_to_bin(a.month);
        a.year = bcd_to_bin(a.year);
    }
    if (!(regb & RTC_B_24H)) {
        a.hour = (a.hour & 0x7F) % 12 + ((a.hour & 0x80) ? 12 : 0);
    }

    /* The chip only stores two digits; assume 2000-2099. */
    a.year += 2000;
    *t = a;
}
