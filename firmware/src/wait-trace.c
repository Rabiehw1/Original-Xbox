/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Wait and wake trace. See wait-trace.h. */
#include <stdbool.h>
#include <stddef.h>
#include "console.h"
#include "cpu.h"
#include "mm.h"
#include "sched.h"
#include "timer.h"
#include "wait-trace.h"

#define RING 4096u
#define POLL_MAX 8u
#define STARVED_MS 1000u

struct entry {
    uint32_t tick;
    uint8_t op, task;
    uint16_t pad;
    const void *object;
    uint32_t a, b;
};

static struct entry ring[RING] FW_PRIVATE_BSS;
static uint32_t next;   /* total entries written; ring[next % RING] is next */

static struct {
    uint32_t ordinal, count, since;
    const void *objects[POLL_MAX];
} polls[SCHED_TASK_COUNT];

void wait_trace(enum wait_trace_op op, const void *object, uint32_t a,
                uint32_t b)
{
    uint32_t flags = cpu_irq_save();
    struct entry *e = &ring[next++ % RING];
    e->tick = timer_ticks();
    e->op = (uint8_t)op;
    e->task = (uint8_t)sched_current_id();
    e->object = object;
    e->a = a;
    e->b = b;
    cpu_irq_restore(flags);
}

void wait_trace_poll_begin(const void *const *objects, uint32_t count,
                           uint32_t ordinal)
{
    unsigned task = sched_current_id();
    if (task >= SCHED_TASK_COUNT) {
        return;
    }
    uint32_t flags = cpu_irq_save();
    polls[task].ordinal = ordinal;
    polls[task].since = timer_ticks();
    polls[task].count = count < POLL_MAX ? count : POLL_MAX;
    for (uint32_t i = 0; i < polls[task].count; i++) {
        polls[task].objects[i] = objects[i];
    }
    cpu_irq_restore(flags);
}

void wait_trace_poll_end(void)
{
    unsigned task = sched_current_id();
    if (task < SCHED_TASK_COUNT) {
        polls[task].count = 0;
    }
}

static bool same_object(const void *x, const void *y)
{
    if (x == y) {
        return true;
    }
    uint32_t px = mm_lookup_physical((uint32_t)(uintptr_t)x);
    return px && px == mm_lookup_physical((uint32_t)(uintptr_t)y);
}

static const char *const op_names[] = {
    "?", "block", "wake", "ready", "timeout", "resume", "signal", "reset",
    "done",
};

static const char *const state_names[] = {
    "free", "ready", "sleeping", "blocked", "exited",
};

/* What a waiter's object saw after the waiter started waiting. */
struct finding {
    bool valid, polled, block_seen, lost;
    unsigned task;
    const void *object;
    uint32_t ordinal, timeout, since;
    uint32_t signals, pulses, wakes_missed, taken_by_other;
    struct entry first_missed, last_missed;
    struct entry history[6];
    unsigned history_count;
};

static void describe(const struct entry *e, uint32_t now)
{
    const char *name = e->op < sizeof(op_names) / sizeof(op_names[0]) ?
                       op_names[e->op] : "?";
    kprintf("%u ms ago task %u %s", now - e->tick, e->task, name);
    switch (e->op) {
    case WT_SIGNAL:
        kprintf(" (#%u, state %d, woke %u)", e->b & 0xffff, (int32_t)e->a,
                e->b >> 16);
        break;
    case WT_RESET:
        kprintf(" (#%u, was %d)", e->b, (int32_t)e->a);
        break;
    case WT_WAKE:
        kprintf(" (tasks %04x, max %u)", e->a, e->b);
        break;
    case WT_READY:
    case WT_TIMEOUT:
        kprintf(" task %u", e->a);
        break;
    case WT_DONE:
        kprintf(" (#%u -> %08x)", e->b, e->a);
        break;
    case WT_BLOCK:
        if (e->a == SCHED_FOREVER) {
            kprintf(" (no timeout)");
        } else {
            kprintf(" (%u ms)", e->a);
        }
        break;
    default:
        break;
    }
}

/* With interrupts off: scan the ring for what happened to one object
 * after `start` (an index into the total sequence). */
static void scan_object(struct finding *f, uint32_t start)
{
    for (uint32_t i = start; i != next; i++) {
        const struct entry *e = &ring[i % RING];
        if (!same_object(e->object, f->object)) {
            continue;
        }
        if (f->history_count < 6) {
            f->history[f->history_count++] = *e;
        } else {
            for (unsigned k = 1; k < 6; k++) {
                f->history[k - 1] = f->history[k];
            }
            f->history[5] = *e;
        }
        bool missed = false;
        if (e->op == WT_SIGNAL) {
            f->signals++;
            uint32_t ordinal = e->b & 0xffff;
            f->pulses += ordinal == 123 || ordinal == 205;
            missed = (e->b >> 16) == 0 && (int32_t)e->a > 0;
        } else if (e->op == WT_WAKE && !(e->a & (1u << f->task)) &&
                   e->a == 0) {
            missed = true;
        } else if ((e->op == WT_DONE || e->op == WT_RESUME) &&
                   e->task != f->task) {
            f->taken_by_other++;
        }
        if (missed) {
            if (!f->wakes_missed) {
                f->first_missed = *e;
            }
            f->last_missed = *e;
            f->wakes_missed++;
        }
    }
}

void wait_trace_report(void)
{
    static struct finding findings[SCHED_TASK_COUNT];
    struct sched_task_info info[SCHED_TASK_COUNT];
    uint32_t flags = cpu_irq_save();
    uint32_t now = timer_ticks();
    uint32_t total = next;
    uint32_t oldest = total > RING ? total - RING : 0;
    unsigned top_running = 0;

    for (unsigned t = 0; t < SCHED_TASK_COUNT; t++) {
        sched_task_info(t, &info[t]);
        struct finding *f = &findings[t];
        *f = (struct finding){.task = t};
        if (t && info[t].state == SCHED_STATE_BLOCKED) {
            f->valid = true;
            f->object = info[t].wait_object;
            f->since = info[t].state_since;
            f->timeout = !info[t].has_deadline ? SCHED_FOREVER :
                         (int32_t)(info[t].wake_at - now) > 0 ?
                         info[t].wake_at - now : 0;
            /* Find this wait's block entry, newest first. */
            uint32_t start = oldest;
            for (uint32_t i = total; i != oldest; i--) {
                const struct entry *e = &ring[(i - 1) % RING];
                if (e->op == WT_BLOCK && e->task == t) {
                    start = i;
                    f->block_seen = true;
                    break;
                }
            }
            scan_object(f, start);
        } else if (t && polls[t].count &&
                   (info[t].state == SCHED_STATE_SLEEPING ||
                    info[t].state == SCHED_STATE_READY)) {
            f->valid = f->polled = true;
            f->ordinal = polls[t].ordinal;
            f->since = polls[t].since;
            /* Report the first polled object; scan each for signals. */
            for (uint32_t k = 0; k < polls[t].count; k++) {
                struct finding g = {.task = t, .object = polls[t].objects[k]};
                uint32_t start = oldest;
                for (uint32_t i = total; i != oldest; i--) {
                    if ((int32_t)(ring[(i - 1) % RING].tick - f->since) < 0) {
                        start = i;
                        break;
                    }
                }
                scan_object(&g, start);
                /* A polled waiter sees signals through the object state,
                 * so only a pulse (signal then reset with nobody woken)
                 * is lost. Keep the object with the most signals. */
                if (k == 0 || g.signals > f->signals) {
                    g.valid = g.polled = true;
                    g.ordinal = f->ordinal;
                    g.since = f->since;
                    g.wakes_missed = 0;
                    *f = g;
                }
            }
        }
        if (info[t].running && info[t].priority > top_running) {
            top_running = info[t].priority;
        }
    }
    cpu_irq_restore(flags);

    kprintf("  [wait] %u events traced (%u in the ring), %u alias wakes\n",
            total, total - oldest, sched_alias_wakes());
    kprintf("  [wait] tasks:");
    for (unsigned t = 1; t < SCHED_TASK_COUNT; t++) {
        const struct sched_task_info *ti = &info[t];
        if (ti->state == SCHED_STATE_FREE) {
            continue;
        }
        kprintf(" %u=%s%s/p%u/%ums", t, state_names[ti->state],
                ti->running ? "*" : "", ti->priority, now - ti->state_since);
    }
    kprintf("\n");

    for (unsigned t = 1; t < SCHED_TASK_COUNT; t++) {
        const struct sched_task_info *ti = &info[t];
        if (ti->state == SCHED_STATE_READY && !ti->running &&
            now - ti->last_run >= STARVED_MS) {
            kprintf("  [wait] STARVED: task %u (priority %u) ready but not run "
                    "for %u ms\n", t, ti->priority, now - ti->last_run);
        }
        const struct finding *f = &findings[t];
        if (!f->valid) {
            continue;
        }
        if (f->polled) {
            kprintf("  [wait] task %u polling in #%u for %u ms, e.g. %08x: "
                    "%u signals since\n", t, f->ordinal, now - f->since,
                    (uint32_t)(uintptr_t)f->object, f->signals);
            if (f->pulses) {
                kprintf("  [wait]   LOST WAKEUP? %u pulses on it; a polling "
                        "waiter cannot see a pulse\n", f->pulses);
            }
        } else {
            kprintf("  [wait] task %u blocked %u ms on %08x", t,
                    now - f->since, (uint32_t)(uintptr_t)f->object);
            if (f->timeout == SCHED_FOREVER) {
                kprintf(", no timeout");
            } else {
                kprintf(", %u ms left", f->timeout);
            }
            kprintf(f->block_seen ? "" : " (block older than the trace)");
            kprintf(": %u signals since, %u taken by others\n", f->signals,
                    f->taken_by_other);
            if (f->wakes_missed) {
                kprintf("  [wait]   LOST WAKEUP? %u signal/wake with no waiter "
                        "woken while task %u waited; first ", f->wakes_missed, t);
                describe(&f->first_missed, now);
                kprintf(", last ");
                describe(&f->last_missed, now);
                kprintf("\n");
            }
        }
        if (f->history_count && (f->wakes_missed || f->pulses ||
                                 (!f->polled && f->signals))) {
            for (unsigned k = 0; k < f->history_count; k++) {
                kprintf("  [wait]     ");
                describe(&f->history[k], now);
                kprintf("\n");
            }
        }
    }
}
