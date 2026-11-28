/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox thread export signatures from XboxDev/nxdk's xboxkrnl.h. */
#include "xbox-thread.h"
#include "xbox-apc.h"
#include "xbox-sync.h"
#include "xbe-tls.h"
#include "cpu.h"
#include "mm.h"
#include "sched.h"
#include <stddef.h>

#define STDCALL __attribute__((stdcall))
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_INVALID_HANDLE 0xc0000008u
#define STATUS_INSUFFICIENT_RESOURCES 0xc000009au
#define STATUS_TIMEOUT 0x102u
#define THREAD_HANDLE 0x54000000u
#define MAX_STACK (1u << 20)

typedef void (STDCALL *start_routine)(void *);
typedef void (STDCALL *system_routine)(start_routine, void *);

extern uint32_t xbe_call_on_stack(uint32_t entry, void *top, uint32_t fs,
                                  void **saved_stack, void *arg);
extern _Noreturn void xbe_return_to_kernel(void *saved_stack, uint32_t status);

static struct worker {
    uint32_t handle, pages, task;
    bool running, accepting_apc;
    uint8_t *stack;
    void *kernel_stack;
    struct xbe_tls tls;
    start_routine start;
    system_routine system;
    void *argument;
} workers[8];

static uint32_t image_base, image_size, tls_directory, generation, launch_task;
static void *launch_stack;
static bool active, closing;

void xbox_threads_begin(uint32_t base, uint32_t size, uint32_t tls)
{
    image_base = base;
    image_size = size;
    tls_directory = tls;
    launch_task = sched_current_id();
    closing = false;
    active = true;
}

uint32_t xbox_threads_run(uint32_t entry, void *top, uint32_t fs)
{
    return xbe_call_on_stack(entry, top, fs, &launch_stack, NULL);
}

static uint32_t worker_entry(struct worker *worker)
{
    if (worker->system) {
        worker->system(worker->start, worker->argument);
    } else {
        worker->start(worker->argument);
    }
    return 0;
}

static void run_worker(void *argument)
{
    struct worker *worker = argument;
    xbe_call_on_stack((uintptr_t)worker_entry,
                      worker->stack + worker->pages * MM_PAGE_SIZE,
                      worker->tls.selector, &worker->kernel_stack, worker);
    uint32_t flags = cpu_irq_save();
    worker->accepting_apc = false;
    xbox_apc_clear(sched_current_id());
    cpu_irq_restore(flags);
    xbox_sync_thread_exit();
    xbe_tls_release(&worker->tls);
    mm_free_pages(worker->stack, worker->pages);

    flags = cpu_irq_save();
    worker->running = false;
    sched_wake(worker, UINT32_MAX);
    cpu_irq_restore(flags);
}

static uint32_t STDCALL create_thread(uint32_t *handle, uint32_t extension,
                                      uint32_t stack_size, uint32_t tls_size,
                                      uint32_t *id, start_routine start, void *arg,
                                      uint8_t suspended, uint8_t debugger,
                                      system_routine system)
{
    if (extension || suspended || debugger) {
        return STATUS_NOT_SUPPORTED;
    }
    if (!handle || !start || stack_size > MAX_STACK || tls_size > MAX_STACK) {
        return STATUS_INVALID_PARAMETER;
    }

    /* Rescheduling is disabled while selecting and initializing a slot. */
    sched_preempt_disable();
    if (!active || closing) {
        sched_preempt_enable();
        return STATUS_NOT_SUPPORTED;
    }
    unsigned slot = 0;
    while (slot < sizeof(workers) / sizeof(workers[0]) &&
           (workers[slot].running || workers[slot].handle)) {
        slot++;
    }
    uint32_t result = STATUS_INSUFFICIENT_RESOURCES;
    if (slot < sizeof(workers) / sizeof(workers[0])) {
        struct worker *worker = &workers[slot];
        uint32_t pages = 2 + (stack_size + MM_PAGE_SIZE - 1) / MM_PAGE_SIZE;
        uint8_t *stack = mm_alloc_pages(pages);
        if (stack) {
            *worker = (struct worker){
                .stack = stack, .pages = pages, .start = start, .system = system,
                .argument = arg, .running = true,
            };
            int task = -1;
            if (xbe_tls_prepare(&worker->tls, image_base, image_size, tls_directory,
                                stack, stack + pages * MM_PAGE_SIZE, slot + 1,
                                tls_size) == XBE_OK) {
                task = sched_create_slot(run_worker, worker);
            }
            if (task > 0) {
                worker->task = task;
                worker->accepting_apc = true;
                xbox_apc_clear(task);
                worker->handle = THREAD_HANDLE | ((++generation & 0xfffffu) << 4) | slot;
                *handle = worker->handle;
                if (id) {
                    *id = worker->handle;
                }
                result = 0;
            } else {
                xbe_tls_release(&worker->tls);
                mm_free_pages(stack, pages);
                worker->running = false;
            }
        }
    }
    sched_preempt_enable();
    return result;
}

static _Noreturn void STDCALL terminate_thread(uint32_t status)
{
    unsigned task = sched_current_id();
    if (active && task == launch_task) {
        xbe_return_to_kernel(launch_stack, status);
    }
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
        if (workers[i].running && workers[i].task == task) {
            xbe_return_to_kernel(workers[i].kernel_stack, status);
        }
    }
    /* Only title entry points and their workers can call this export. */
    for (;;) {
        sched_sleep(1000);
    }
}

bool xbox_thread_close(uint32_t handle, uint32_t *status)
{
    if ((handle & 0xff000008u) != THREAD_HANDLE) {
        return false;
    }
    uint32_t flags = cpu_irq_save();
    struct worker *worker = &workers[handle & 7];
    *status = STATUS_INVALID_HANDLE;
    if (worker->handle == handle) {
        worker->handle = 0;
        *status = 0;
    }
    cpu_irq_restore(flags);
    return true;
}

unsigned xbox_thread_apc_target(uint32_t handle)
{
    if (handle == 0xfffffffeu && active) {
        return sched_current_id();
    }
    if ((handle & 0xff000008u) != THREAD_HANDLE) {
        return 0;
    }
    struct worker *worker = &workers[handle & 7];
    return worker->handle == handle && worker->accepting_apc ? worker->task : 0;
}

static uint32_t STDCALL wait_thread(uint32_t handle, int8_t mode,
                                    uint8_t alertable, const int64_t *time)
{
    if (mode < 0 || mode > 1 || (time && (*time > 0 || *time < -(int64_t)UINT32_MAX))) {
        return STATUS_NOT_SUPPORTED;
    }
    uint32_t units = time ? (uint32_t)-*time : 0;
    uint32_t ms = time ? units / 10000 + (units % 10000 != 0) : SCHED_FOREVER;
    uint32_t status;
    if (xbox_sync_wait(handle, ms, alertable, &status)) {
        if (status == XBOX_STATUS_USER_APC) {
            xbox_apc_deliver();
        }
        return status;
    }
    if ((handle & 0xff000008u) != THREAD_HANDLE) {
        return STATUS_INVALID_HANDLE;
    }

    uint32_t flags = cpu_irq_save();
    struct worker *worker = &workers[handle & 7];
    uint32_t result = STATUS_INVALID_HANDLE;
    if (worker->handle == handle) {
        result = 0;
        if (alertable && xbox_apc_pending()) {
            result = XBOX_STATUS_USER_APC;
        } else if (worker->running) {
            int wait = xbox_apc_block(worker, ms, alertable);
            result = wait == SCHED_INTERRUPTED ? XBOX_STATUS_USER_APC :
                     wait == SCHED_TIMED_OUT ? STATUS_TIMEOUT : 0;
        }
    }
    cpu_irq_restore(flags);
    if (result == XBOX_STATUS_USER_APC) {
        xbox_apc_deliver();
    }
    return result;
}

static uint32_t STDCALL wait_thread_default(uint32_t handle, uint8_t alertable,
                                            const int64_t *time)
{
    return wait_thread(handle, 0, alertable, time);
}

void xbox_threads_finish(void)
{
    xbox_apc_clear(sched_current_id());
    xbox_sync_thread_exit();
    uint32_t flags = cpu_irq_save();
    closing = true;
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
        while (workers[i].running) {
            sched_block(&workers[i], SCHED_FOREVER);
        }
        workers[i].handle = 0;
    }
    active = false;
    launch_stack = NULL;
    cpu_irq_restore(flags);
}

uint32_t xbox_thread_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 233: return (uintptr_t)wait_thread_default;
    case 234: return (uintptr_t)wait_thread;
    case 255: return (uintptr_t)create_thread;
    case 258: return (uintptr_t)terminate_thread;
    default: return 0;
    }
}
