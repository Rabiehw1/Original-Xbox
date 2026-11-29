/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox thread export signatures from XboxDev/nxdk's xboxkrnl.h. */
#include "xbox-thread.h"
#include "xbox-sync.h"
#include "xbe-tls.h"
#include "cpu.h"
#include "mm.h"
#include "sched.h"
#include "console.h"
#include "timer.h"
#include "xbox-kernel.h"
#include "xbox-calltrace.h"
#include <stddef.h>

#define STDCALL __attribute__((stdcall))
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_INVALID_HANDLE 0xc0000008u
#define STATUS_INSUFFICIENT_RESOURCES 0xc000009au
#define STATUS_TIMEOUT 0x102u
#define STATUS_USER_APC 0xc0u
#define CURRENT_THREAD 0xfffffffeu
#define THREAD_HANDLE 0x54000000u
#define MAX_STACK (1u << 20)

typedef void (STDCALL *start_routine)(void *);
typedef void (STDCALL *system_routine)(start_routine, void *);

extern uint32_t xbe_call_on_stack(uint32_t entry, void *top, uint32_t fs,
                                  void **saved_stack, void *arg);
extern _Noreturn void xbe_return_to_kernel(void *saved_stack, uint32_t status);

static struct worker {
    uint32_t handle, pages, task;
    bool running;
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
static uint32_t apc_count[SCHED_TASK_COUNT];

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
    xbe_call_on_stack((uintptr_t)worker_entry, worker->tls.stack_top,
                      worker->tls.selector, &worker->kernel_stack, worker);
    xbox_sync_thread_exit();
    xbe_tls_release(&worker->tls);
    mm_free_pages(worker->stack, worker->pages);

    uint32_t flags = cpu_irq_save();
    apc_count[worker->task] = 0;
    worker->running = false;
    sched_wake(worker, UINT32_MAX);
    cpu_irq_restore(flags);
}

static uint32_t create_thread_inner(uint32_t *handle, uint32_t extension,
                                    uint32_t stack_size, uint32_t tls_size,
                                    uint32_t *id, start_routine start, void *arg,
                                    uint8_t suspended, uint8_t debugger,
                                    system_routine system);

static uint32_t STDCALL create_thread(uint32_t *handle, uint32_t extension,
                                      uint32_t stack_size, uint32_t tls_size,
                                      uint32_t *id, start_routine start, void *arg,
                                      uint8_t suspended, uint8_t debugger,
                                      system_routine system)
{
    uint32_t status = create_thread_inner(handle, extension, stack_size, tls_size,
                                          id, start, arg, suspended, debugger,
                                          system);
    kprintf("  [kernel] PsCreateSystemThreadEx start=%08x ext=%u stack=%u tls=%u "
            "suspended=%u debugger=%u system=%08x -> %08x handle=%08x\n", (uint32_t)start,
            extension, stack_size, tls_size, suspended, debugger, (uint32_t)system, status,
            handle && !status ? *handle : 0);
    return status;
}

static uint32_t create_thread_inner(uint32_t *handle, uint32_t extension,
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
            if (xbe_tls_prepare(&worker->tls, image_base, image_size, tls_directory,
                                stack, stack + pages * MM_PAGE_SIZE, slot + 1,
                                tls_size) == XBE_OK && sched_create_with_id(run_worker, worker, &worker->task) == 0) {
                apc_count[worker->task] = 0;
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

/* ---- user APCs ------------------------------------------------------------
 * NtQueueApcThread queues a call for a thread; it runs when that thread
 * next enters an alertable wait, which then returns STATUS_USER_APC
 * (WDK semantics). Routines are called as stdcall (arg1, arg2, arg3). */

#define MAX_APCS 16
static struct {
    uint32_t routine, args[3];
} apc_queue[SCHED_TASK_COUNT][MAX_APCS];
static uint8_t apc_signal[SCHED_TASK_COUNT];  /* wake address for alertable waits */

/* The scheduler task of a thread handle (or the current thread). */
static bool handle_task(uint32_t handle, unsigned *task)
{
    if (handle == CURRENT_THREAD) {
        *task = sched_current_id();
        return *task < SCHED_TASK_COUNT;
    }
    if ((handle & 0xff000008u) == THREAD_HANDLE) {
        struct worker *worker = &workers[handle & 7];
        if (worker->handle == handle && worker->running) {
            *task = worker->task;
            return true;
        }
    }
    return false;
}

uint32_t xbox_thread_queue_apc(uint32_t handle, uint32_t routine, uint32_t a1,
                               uint32_t a2, uint32_t a3)
{
    unsigned task;
    if (!routine) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t flags = cpu_irq_save();
    uint32_t status = STATUS_INVALID_HANDLE;
    if (handle_task(handle, &task)) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        if (apc_count[task] < MAX_APCS) {
            unsigned n = apc_count[task]++;
            apc_queue[task][n].routine = routine;
            apc_queue[task][n].args[0] = a1;
            apc_queue[task][n].args[1] = a2;
            apc_queue[task][n].args[2] = a3;
            sched_wake(&apc_signal[task], UINT32_MAX);
            status = 0;
        }
    }
    cpu_irq_restore(flags);
    if (status == STATUS_INVALID_HANDLE) {
        static bool dumped;
        kprintf("  [kernel] APC for unknown thread handle %08x (routine %08x)\n",
                handle, routine);
        if (!dumped) {
            dumped = true;
            xbox_trace_dump(120);
        }
    }
    return status;
}

/* Run the current thread's queued APCs. True if any ran. */
static bool deliver_apcs(void)
{
    unsigned task = sched_current_id();
    if (task >= SCHED_TASK_COUNT) {
        return false;
    }
    bool ran = false;
    for (;;) {
        uint32_t flags = cpu_irq_save();
        uint32_t routine = 0, args[3];
        if (apc_count[task]) {
            routine = apc_queue[task][0].routine;
            for (unsigned i = 0; i < 3; i++) {
                args[i] = apc_queue[task][0].args[i];
            }
            for (unsigned i = 1; i < apc_count[task]; i++) {
                apc_queue[task][i - 1] = apc_queue[task][i];
            }
            apc_count[task]--;
        }
        cpu_irq_restore(flags);
        if (!routine) {
            return ran;
        }
        uint16_t fs;
        __asm__ volatile ("mov %%fs, %0" : "=rm"(fs));
        xbox_call_title(fs, routine, 3, args);
        ran = true;
    }
}

/* An alertable sleep: returns STATUS_USER_APC if APCs ran, else 0 once ms
 * have passed. */
uint32_t xbox_thread_alertable_sleep(uint32_t ms)
{
    if (deliver_apcs()) {
        return STATUS_USER_APC;
    }
    unsigned task = sched_current_id();
    if (ms && task < SCHED_TASK_COUNT) {
        uint32_t flags = cpu_irq_save();
        if (!apc_count[task]) {
            sched_block(&apc_signal[task], ms);
        }
        cpu_irq_restore(flags);
    }
    return deliver_apcs() ? STATUS_USER_APC : 0;
}

static uint32_t STDCALL wait_thread(uint32_t handle, int8_t mode,
                                    uint8_t alertable, const int64_t *time)
{
    if (mode < 0 || mode > 1) {
        return STATUS_NOT_SUPPORTED;
    }
    if (alertable) {
        /* Wait in short slices, running APCs between them. */
        uint32_t total = xbox_timeout_ms(time);
        uint32_t start = timer_ticks();
        for (;;) {
            if (deliver_apcs()) {
                return STATUS_USER_APC;
            }
            uint32_t elapsed = timer_ticks() - start;
            uint32_t left = total == SCHED_FOREVER ? SCHED_FOREVER :
                            elapsed >= total ? 0 : total - elapsed;
            int64_t slice = -(int64_t)(left < 5 ? left : 5) * 10000;
            uint32_t status = wait_thread(handle, mode, 0, &slice);
            if (status != STATUS_TIMEOUT || left <= 5) {
                return status;
            }
        }
    }
    uint32_t ms = xbox_timeout_ms(time);
    uint32_t status;
    if (xbox_sync_wait(handle, ms, &status)) {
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
        if (worker->running &&
            (!ms || sched_block(worker, ms) == SCHED_TIMED_OUT)) {
            result = STATUS_TIMEOUT;
        }
    }
    cpu_irq_restore(flags);
    return result;
}

static uint32_t STDCALL wait_multiple(uint32_t count, const uint32_t *handles,
                                      uint32_t wait_type, int8_t mode,
                                      uint8_t alertable, const int64_t *time)
{
    if (!handles || !count || count > 64 || wait_type > 1 ||
        mode < 0 || mode > 1) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!wait_type) {
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t j = 0; j < i; j++) {
                if (handles[i] == handles[j]) {
                    return STATUS_INVALID_PARAMETER;
                }
            }
        }
    }

    uint32_t limit = xbox_timeout_ms(time);
    uint32_t start = timer_ticks();
    int64_t immediate = 0;
    for (;;) {
        if (alertable && deliver_apcs()) {
            return STATUS_USER_APC;
        }
        uint32_t flags = cpu_irq_save(), ready = 0, first = count;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t handle = handles[i];
            bool available;
            if ((handle & 0xff000008u) == THREAD_HANDLE) {
                const struct worker *worker = &workers[handle & 7];
                if (worker->handle != handle) {
                    cpu_irq_restore(flags);
                    return STATUS_INVALID_HANDLE;
                }
                available = !worker->running;
            } else if (!xbox_sync_wait_ready(handle, &available)) {
                cpu_irq_restore(flags);
                return STATUS_INVALID_HANDLE;
            }
            if (available) {
                if (first == count) {
                    first = i;
                }
                ready++;
            }
        }
        if (wait_type == 1 && ready) {
            uint32_t result = wait_thread(handles[first], mode, 0, &immediate);
            cpu_irq_restore(flags);
            return result + first;
        }
        if (ready == count) {
            uint32_t result = 0;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t status = wait_thread(handles[i], mode, 0, &immediate);
                if (status && !result) {
                    result = status + i;
                }
            }
            cpu_irq_restore(flags);
            return result;
        }
        cpu_irq_restore(flags);
        if (limit != SCHED_FOREVER && timer_ticks() - start >= limit) {
            return STATUS_TIMEOUT;
        }
        sched_sleep(1);
    }
}

static uint32_t STDCALL wait_thread_default(uint32_t handle, uint8_t alertable,
                                            const int64_t *time)
{
    return wait_thread(handle, 0, alertable, time);
}

void xbox_threads_finish(void)
{
    xbox_sync_thread_exit();
    uint32_t flags = cpu_irq_save();
    /* A title's first thread often ends right after starting its main
     * thread (PsTerminateSystemThread); the title runs on. Wait until no
     * thread of the title is left, letting running threads create more. */
    for (;;) {
        bool any = false;
        for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
            if (workers[i].running) {
                any = true;
                sched_block(&workers[i], SCHED_FOREVER);
                break;
            }
        }
        if (!any) {
            break;
        }
    }
    closing = true;
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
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
    case 235: return (uintptr_t)wait_multiple;
    case 255: return (uintptr_t)create_thread;
    case 258: return (uintptr_t)terminate_thread;
    default: return 0;
    }
}

/* Finish an overlapped I/O request that completed synchronously: set its
 * event and queue its APC routine (ApcContext, IoStatusBlock, 0) to the
 * calling thread, as the I/O manager does on completion (WDK). */
void xbox_io_completed(uint32_t event, uint32_t apc, uint32_t apc_context,
                       void *iosb)
{
    if (event) {
        xbox_sync_set_event(event);
    }
    if (apc) {
        xbox_thread_queue_apc(CURRENT_THREAD, apc, apc_context,
                              (uint32_t)iosb, 0);
    }
}
