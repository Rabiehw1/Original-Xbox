/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox APC signatures from nxdk and the Win32 I/O completion ABI. */
#include "xbox-apc.h"
#include "xbox-thread.h"
#include "cpu.h"
#include "sched.h"

#define STDCALL __attribute__((stdcall))
#define APC_CAPACITY 8

struct apc {
    xbox_apc_fn routine;
    void *a, *b, *c;
};

static struct {
    struct apc items[APC_CAPACITY];
    unsigned head, count;
    bool alertable;
} queues[SCHED_TASK_COUNT];

extern uint32_t STDCALL xbox_status_to_dos(uint32_t status);

void xbox_apc_clear(unsigned task)
{
    uint32_t flags = cpu_irq_save();
    queues[task].head = queues[task].count = 0;
    queues[task].alertable = false;
    cpu_irq_restore(flags);
}

bool xbox_apc_enqueue(unsigned task, xbox_apc_fn routine, void *a, void *b, void *c)
{
    if (!task || task >= SCHED_TASK_COUNT || !routine ||
        queues[task].count == APC_CAPACITY) {
        return false;
    }
    unsigned pos = (queues[task].head + queues[task].count) % APC_CAPACITY;
    queues[task].items[pos] = (struct apc){routine, a, b, c};
    queues[task].count++;
    if (queues[task].alertable) {
        sched_interrupt_wait(task);
    }
    return true;
}

/* The queue and the blocked state are inspected with interrupts disabled. */
bool xbox_apc_pending(void)
{
    return queues[sched_current_id()].count != 0;
}

int xbox_apc_block(const void *object, uint32_t timeout, bool alertable)
{
    unsigned task = sched_current_id();
    if (alertable && xbox_apc_pending()) {
        return SCHED_INTERRUPTED;
    }
    queues[task].alertable = alertable;
    int result = timeout ? sched_block(object, timeout) : SCHED_TIMED_OUT;
    queues[task].alertable = false;
    return result;
}

void xbox_apc_deliver(void)
{
    unsigned task = sched_current_id();
    uint32_t flags = cpu_irq_save();
    unsigned count = queues[task].count;
    while (count-- && queues[task].count) {
        struct apc item = queues[task].items[queues[task].head];
        queues[task].head = (queues[task].head + 1) % APC_CAPACITY;
        queues[task].count--;
        cpu_irq_restore(flags);
        item.routine(item.a, item.b, item.c);
        flags = cpu_irq_save();
    }
    cpu_irq_restore(flags);
}

static uint32_t STDCALL queue_thread(uint32_t handle, xbox_apc_fn routine,
                                     void *a, void *b, void *c)
{
    if (!routine) {
        return 0xc000000du;
    }
    uint32_t flags = cpu_irq_save();
    unsigned task = xbox_thread_apc_target(handle);
    uint32_t status = !task ? 0xc0000008u :
                      xbox_apc_enqueue(task, routine, a, b, c) ? 0 : 0xc000009au;
    cpu_irq_restore(flags);
    return status;
}

struct io_status {
    uint32_t status, transferred;
};

typedef void (STDCALL *io_completion)(uint32_t, uint32_t, struct io_status *);

static void STDCALL dispatch_io(io_completion callback, struct io_status *io,
                                 uint32_t reserved)
{
    (void)reserved;
    if (callback && io) {
        bool failed = (int32_t)io->status < 0;
        callback(failed ? xbox_status_to_dos(io->status) : 0,
                 failed ? 0 : io->transferred, io);
    }
}

uint32_t xbox_apc_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 206: return (uintptr_t)queue_thread;
    case 232: return (uintptr_t)dispatch_io;
    default: return 0;
    }
}
