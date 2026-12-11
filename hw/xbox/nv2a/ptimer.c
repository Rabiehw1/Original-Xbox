/*
 * QEMU Geforce NV2A implementation
 * PTIMER - time measurement and time-based alarms
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2018-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "nv2a_int.h"

#define CLOCK_HIGH_MASK 0x1fffffffULL
#define ALARM_MASK 0xffffffe0ULL

#define PTIMER_REG_TIME_HIGH_MASK ((uint64_t)CLOCK_HIGH_MASK << 32)
#define PTIMER_REG_TIME_LOW_MASK 0xffffffffULL
#define PTIMER_REG_TIME_MASK (PTIMER_REG_TIME_HIGH_MASK | ALARM_MASK)

#define PTIMER_INTERNAL_TIME_SHIFT 5
#define PTIMER_REG_TIME_PER_TICK (1ULL << PTIMER_INTERNAL_TIME_SHIFT)

#define PTIMER_INTERNAL_TIME_MASK \
    (PTIMER_REG_TIME_MASK >> PTIMER_INTERNAL_TIME_SHIFT)

#define PTIMER_INTERNAL_TO_REG_TIME(internal_ticks) \
    (((uint64_t)(internal_ticks) << PTIMER_INTERNAL_TIME_SHIFT) & \
     PTIMER_REG_TIME_MASK)

#define PTIMER_REG_TO_INTERNAL_TIME(reg_time) \
    (((uint64_t)(reg_time) >> PTIMER_INTERNAL_TIME_SHIFT) & \
     PTIMER_INTERNAL_TIME_MASK)

#define PTIMER_MAKE_REG_TIME(time_1, time_0)          \
    ((((uint64_t)(time_1) & CLOCK_HIGH_MASK) << 32) | \
     ((uint64_t)(time_0) & PTIMER_REG_TIME_LOW_MASK))

#define PTIMER_REG_TIME_GET_TIME_0(reg_time) \
    ((uint32_t)((reg_time) & PTIMER_REG_TIME_LOW_MASK))

#define PTIMER_REG_TIME_GET_TIME_1(reg_time) \
    ((uint32_t)(((reg_time) >> 32) & CLOCK_HIGH_MASK))

static struct {
    bool enabled;
    QEMUTimer heartbeat;
    uint64_t long_fifo_waits;
    uint64_t writes, alarms, acknowledgements, past_writes;
    int64_t due_ns, last_report_ns, worst_late_ns;
} ptimer_probe;

static void report_ptimer(NV2AState *d, int64_t now)
{
    if (!ptimer_probe.enabled ||
        now - ptimer_probe.last_report_ns < NANOSECONDS_PER_SECOND) {
        return;
    }
    ptimer_probe.last_report_ns = now;
    fprintf(stderr, "[ptimer-probe] host_us=%" PRId64 " virtual_ms=%" PRId64
            " writes=%" PRIu64 " fired=%" PRIu64 " ack=%" PRIu64
            " writes_behind_counter=%" PRIu64 " worst_late_us=%" PRId64
            " enabled=%08x pending=%08x fifo_waits=%" PRIu64 "\n",
            g_get_monotonic_time(), now / 1000000, ptimer_probe.writes, ptimer_probe.alarms,
            ptimer_probe.acknowledgements, ptimer_probe.past_writes,
            ptimer_probe.worst_late_ns / 1000, d->ptimer.enabled_interrupts,
            d->ptimer.pending_interrupts, ptimer_probe.long_fifo_waits);
    ptimer_probe.worst_late_ns = 0;
}

static void report_gpu_progress(NV2AState *d, int64_t now)
{
    if (qemu_mutex_trylock(&d->pfifo.lock) != 0) {
        return;
    }
    if (qemu_mutex_trylock(&d->pgraph.lock) != 0) {
        qemu_mutex_unlock(&d->pfifo.lock);
        return;
    }
    fprintf(stderr, "[gpu-progress] virtual_ms=%" PRId64
            " get=%08x put=%08x dma_state=%08x dma_push=%08x pull=%08x"
            " pfifo_irq=%08x pg_irq=%08x surface=%08x scanout=%08" HWADDR_PRIx
            " frame=%d draw=%d wait_flip=%d wait_nop=%d wait_context=%d\n",
            now / 1000000,
            qatomic_read(&d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET]),
            d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT],
            d->pfifo.regs[NV_PFIFO_CACHE1_DMA_STATE],
            d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUSH],
            d->pfifo.regs[NV_PFIFO_CACHE1_PULL0],
            d->pfifo.pending_interrupts, d->pgraph.pending_interrupts,
            pgraph_reg_r(&d->pgraph, NV_PGRAPH_SURFACE), d->pcrtc.start,
            d->pgraph.frame_time, d->pgraph.draw_time, d->pgraph.waiting_for_flip,
            d->pgraph.waiting_for_nop, d->pgraph.waiting_for_context_switch);
    qemu_mutex_unlock(&d->pgraph.lock);
    qemu_mutex_unlock(&d->pfifo.lock);
}

static void ptimer_heartbeat(void *opaque)
{
    NV2AState *d = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    report_ptimer(d, now);
    report_gpu_progress(d, now);
    timer_mod(&ptimer_probe.heartbeat, now + NANOSECONDS_PER_SECOND);
}

void ptimer_probe_fifo_lock(NV2AState *d, const char *operation, hwaddr addr)
{
    int64_t start = ptimer_probe.enabled ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
    qemu_mutex_lock(&d->pfifo.lock);
    if (!start) {
        return;
    }
    int64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - start;
    if (elapsed >= 10000000 && ++ptimer_probe.long_fifo_waits <= 80) {
        fprintf(stderr, "[ptimer-fifo] virtual_ms=%" PRId64
                " %s addr=%05" HWADDR_PRIx " wait_us=%" PRId64 "\n",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000,
                operation, addr, elapsed / 1000);
    }
}

static void ptimer_alarm_fired(void *opaque);

void ptimer_reset(NV2AState *d)
{
    d->ptimer.alarm_time = 0;
    d->ptimer.time_offset = 0;
    d->ptimer.numerator = 1;
    d->ptimer.denominator = 1;
    timer_del(&d->ptimer.timer);
}

void ptimer_init(NV2AState *d)
{
    ptimer_probe.enabled = g_getenv("COPPERMINE_PTIMER_TEST") != NULL;
    timer_init_ns(&d->ptimer.timer, QEMU_CLOCK_VIRTUAL, ptimer_alarm_fired, d);
    ptimer_reset(d);
    if (ptimer_probe.enabled) {
        timer_init_ns(&ptimer_probe.heartbeat, QEMU_CLOCK_VIRTUAL,
                      ptimer_heartbeat, d);
        timer_mod(&ptimer_probe.heartbeat,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND);
    }
}

static uint64_t ptimer_get_absolute_clock(NV2AState *d)
{
    return muldiv64(muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                             d->pramdac.core_clock_freq,
                             NANOSECONDS_PER_SECOND),
                    d->ptimer.denominator, d->ptimer.numerator);
}

static inline uint64_t get_internal_clock(NV2AState *d, uint64_t absolute_clock)
{
    return (absolute_clock + d->ptimer.time_offset) & PTIMER_INTERNAL_TIME_MASK;
}

static inline uint64_t get_reg_time(NV2AState *d)
{
    uint64_t internal_clock =
        get_internal_clock(d, ptimer_get_absolute_clock(d));
    return PTIMER_INTERNAL_TO_REG_TIME(internal_clock);
}

static uint64_t ptimer_ticks_to_ns(NV2AState *d, uint64_t internal_ticks)
{
    uint64_t gpu_ticks =
        muldiv64_round_up(internal_ticks, d->ptimer.numerator,
                          d->ptimer.denominator);
    return muldiv64_round_up(gpu_ticks, NANOSECONDS_PER_SECOND,
                             d->pramdac.core_clock_freq);
}

static inline uint64_t ptimer_alarm_distance(uint64_t reg_now,
                                             uint64_t alarm_time)
{
    uint64_t diff = (alarm_time - reg_now) & PTIMER_REG_TIME_MASK;
    if (diff > (PTIMER_REG_TIME_MASK >> 1)) {
        return 0;
    }
    return diff;
}

static inline bool is_alarm_reached(uint64_t reg_now, uint64_t alarm_time)
{
    return !ptimer_alarm_distance(reg_now, alarm_time);
}

static inline uint64_t get_next_alarm_time(uint64_t reg_now, uint64_t alarm_val)
{
    uint32_t now_low = PTIMER_REG_TIME_GET_TIME_0(reg_now);
    uint32_t val_low = alarm_val & ALARM_MASK;
    uint64_t target = (reg_now & ~PTIMER_REG_TIME_LOW_MASK) | val_low;
    if (val_low <= (now_low & ALARM_MASK)) {
        target += 1ULL << 32;
    }
    return target & PTIMER_REG_TIME_MASK;
}

static void schedule_qemu_timer(NV2AState *d)
{
    if (!(d->ptimer.enabled_interrupts & NV_PTIMER_INTR_0_ALARM)) {
        timer_del(&d->ptimer.timer);
        return;
    }

    uint64_t reg_now = get_reg_time(d);
    uint64_t diff_reg_time =
        ptimer_alarm_distance(reg_now, d->ptimer.alarm_time);

    if (!diff_reg_time) {
        d->ptimer.pending_interrupts |= NV_PTIMER_INTR_0_ALARM;
        d->ptimer.alarm_time =
            get_next_alarm_time(reg_now, d->ptimer.alarm_time);
        nv2a_update_irq(d);
        diff_reg_time = ptimer_alarm_distance(reg_now, d->ptimer.alarm_time);
    }

    uint64_t internal_diff_ticks = PTIMER_REG_TO_INTERNAL_TIME(
        ROUND_UP(diff_reg_time, PTIMER_REG_TIME_PER_TICK));
    uint64_t diff_ns = MAX(ptimer_ticks_to_ns(d, internal_diff_ticks), 1);

    int64_t due_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + diff_ns;
    if (ptimer_probe.enabled) {
        ptimer_probe.due_ns = due_ns;
    }
    timer_mod(&d->ptimer.timer, due_ns);
}

static void ptimer_alarm_fired(void *opaque)
{
    NV2AState *d = (NV2AState *)opaque;
    uint64_t reg_now = get_reg_time(d);

    if (is_alarm_reached(reg_now, d->ptimer.alarm_time)) {
        if (ptimer_probe.enabled) {
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            ptimer_probe.alarms++;
            ptimer_probe.worst_late_ns = MAX(ptimer_probe.worst_late_ns,
                                             now - ptimer_probe.due_ns);
            report_ptimer(d, now);
        }
        d->ptimer.pending_interrupts |= NV_PTIMER_INTR_0_ALARM;
        d->ptimer.alarm_time =
            get_next_alarm_time(reg_now, d->ptimer.alarm_time);
        nv2a_update_irq(d);
    }

    schedule_qemu_timer(d);
}

uint64_t ptimer_read(void *opaque, hwaddr addr, unsigned int size)
{
    NV2AState *d = opaque;

    uint64_t r = 0;
    switch (addr) {
    case NV_PTIMER_INTR_0: {
        uint64_t reg_now = get_reg_time(d);
        if (is_alarm_reached(reg_now, d->ptimer.alarm_time)) {
            d->ptimer.pending_interrupts |= NV_PTIMER_INTR_0_ALARM;
            d->ptimer.alarm_time =
                get_next_alarm_time(reg_now, d->ptimer.alarm_time);
            nv2a_update_irq(d);
            schedule_qemu_timer(d);
        }
        r = d->ptimer.pending_interrupts;
    } break;
    case NV_PTIMER_INTR_EN_0:
        r = d->ptimer.enabled_interrupts;
        break;
    case NV_PTIMER_NUMERATOR:
        r = d->ptimer.numerator;
        break;
    case NV_PTIMER_DENOMINATOR:
        r = d->ptimer.denominator;
        break;
    case NV_PTIMER_TIME_0: {
        uint64_t reg_now = get_reg_time(d);
        r = PTIMER_REG_TIME_GET_TIME_0(reg_now);
    } break;
    case NV_PTIMER_TIME_1: {
        uint64_t reg_now = get_reg_time(d);
        r = PTIMER_REG_TIME_GET_TIME_1(reg_now);
    } break;
    case NV_PTIMER_ALARM_0:
        r = PTIMER_REG_TIME_GET_TIME_0(d->ptimer.alarm_time);
        break;
    default:
        break;
    }

    nv2a_reg_log_read(NV_PTIMER, addr, size, r);
    return r;
}

void ptimer_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    NV2AState *d = opaque;

    nv2a_reg_log_write(NV_PTIMER, addr, size, val);

    switch (addr) {
    case NV_PTIMER_INTR_0:
        if (ptimer_probe.enabled && val & NV_PTIMER_INTR_0_ALARM) {
            ptimer_probe.acknowledgements++;
        }
        d->ptimer.pending_interrupts &= ~val;
        nv2a_update_irq(d);
        break;
    case NV_PTIMER_INTR_EN_0:
        if (ptimer_probe.enabled && d->ptimer.enabled_interrupts != val) {
            fprintf(stderr, "[ptimer-enable] virtual_ms=%" PRId64
                    " new=%08x previous=%08x\n",
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000,
                    (uint32_t)val, d->ptimer.enabled_interrupts);
        }
        d->ptimer.enabled_interrupts = val;
        if (val & NV_PTIMER_INTR_0_ALARM) {
            uint64_t reg_now = get_reg_time(d);
            if (is_alarm_reached(reg_now, d->ptimer.alarm_time)) {
                d->ptimer.pending_interrupts |= NV_PTIMER_INTR_0_ALARM;
                d->ptimer.alarm_time =
                    get_next_alarm_time(reg_now, d->ptimer.alarm_time);
            }
            schedule_qemu_timer(d);
        } else {
            timer_del(&d->ptimer.timer);
        }
        nv2a_update_irq(d);
        break;
    case NV_PTIMER_DENOMINATOR:
        d->ptimer.denominator = val;
        if (timer_pending(&d->ptimer.timer)) {
            schedule_qemu_timer(d);
        }
        break;
    case NV_PTIMER_NUMERATOR:
        d->ptimer.numerator = val;
        if (timer_pending(&d->ptimer.timer)) {
            schedule_qemu_timer(d);
        }
        break;
    case NV_PTIMER_ALARM_0: {
        uint64_t reg_now = get_reg_time(d);
        if (ptimer_probe.enabled) {
            uint32_t low = PTIMER_REG_TIME_GET_TIME_0(reg_now);
            ptimer_probe.writes++;
            ptimer_probe.past_writes += (int32_t)((val & ALARM_MASK) - low) <= 0;
            report_ptimer(d, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        d->ptimer.alarm_time = get_next_alarm_time(reg_now, val);
        schedule_qemu_timer(d);
    } break;
    case NV_PTIMER_TIME_0: {
        uint64_t current_reg_time = get_reg_time(d);
        uint64_t target_reg_time = PTIMER_MAKE_REG_TIME(
            PTIMER_REG_TIME_GET_TIME_1(current_reg_time), val & ALARM_MASK);
        uint64_t target_internal = PTIMER_REG_TO_INTERNAL_TIME(target_reg_time);
        d->ptimer.time_offset = target_internal - ptimer_get_absolute_clock(d);
        if (timer_pending(&d->ptimer.timer)) {
            schedule_qemu_timer(d);
        }
    } break;
    case NV_PTIMER_TIME_1: {
        uint64_t current_reg_time = get_reg_time(d);
        uint64_t target_reg_time = PTIMER_MAKE_REG_TIME(
            val, PTIMER_REG_TIME_GET_TIME_0(current_reg_time));
        uint64_t target_internal = PTIMER_REG_TO_INTERNAL_TIME(target_reg_time);
        d->ptimer.time_offset = target_internal - ptimer_get_absolute_clock(d);
        if (timer_pending(&d->ptimer.timer)) {
            schedule_qemu_timer(d);
        }
    } break;
    default:
        break;
    }
}
