/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox thread export signatures from XboxDev/nxdk's xboxkrnl.h. */
#include "xbox-thread.h"
#include "xbox-exports.h"
#include "xbox-sync.h"
#include "xbox-disc-io.h"
#include "xbe-tls.h"
#include "cpu.h"
#include "mm.h"
#include "sched.h"
#include "idt.h"
#include "console.h"
#include "timer.h"
#include "xbox-kernel.h"
#include "xbox-calltrace.h"
#include "wait-trace.h"
#include <stddef.h>

#define STDCALL __attribute__((stdcall))
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_INVALID_HANDLE 0xc0000008u
#define STATUS_OBJECT_TYPE_MISMATCH 0xc0000024u
#define STATUS_SUSPEND_COUNT_EXCEEDED 0xc000004au
#define STATUS_THREAD_IS_TERMINATING 0xc000004bu
#define STATUS_ACCESS_VIOLATION 0xc0000005u
#define STATUS_INSUFFICIENT_RESOURCES 0xc000009au
#define STATUS_TIMEOUT 0x102u
#define STATUS_USER_APC 0xc0u
#define CURRENT_THREAD 0xfffffffeu
#define THREAD_HANDLE 0x54000000u
#define WORKER_SLOTS 16u
#define INITIAL_THREAD_BIT WORKER_SLOTS
#define WORKER_HANDLE_MASK (0xff000000u | INITIAL_THREAD_BIT)
#define WORKER_GENERATION_SHIFT 5
#define MAX_SUSPEND_COUNT 127u
#define MAX_TLS_REQUEST (1u << 20)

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
} workers[WORKER_SLOTS];

static uint32_t image_base, image_size, tls_directory, generation, launch_task;
static void *launch_stack;
static bool active, closing;
static uint32_t suspended_tasks;
_Static_assert(SCHED_TASK_COUNT <= 32, "suspended task mask must fit");
static uint32_t apc_count[SCHED_TASK_COUNT];

/* Public OBJECT_TYPE. A thread's dispatcher header starts at offset zero,
 * so DefaultObject is zero. The object type itself is imported as data. */
static struct {
    uintptr_t allocate, free, close, destroy, parse, default_object;
    uint32_t pool_tag;
} thread_type = { .pool_tag = 0x65726854u }; /* "Thre" */

static struct {
    uintptr_t ready_list[2], thread_list[2];
    uint32_t stack_count, quantum;
    int8_t base_priority;
    uint8_t disable_boost, disable_quantum;
} title_process;
static struct xbe_tls *launch_thread;

static void init_thread_object(struct xbe_tls *tls, uint32_t id, uint32_t start,
                               bool suspended, bool has_handle)
{
    struct title_thread *obj = &tls->object;
    obj->type = 6; /* ThreadObject */
    obj->size = offsetof(struct title_thread, create_time) / 4;
    obj->wait_next = obj->wait_prev = (uintptr_t)&obj->wait_next;
    obj->mutant_next = obj->mutant_prev = (uintptr_t)&obj->mutant_next;
    obj->process = &title_process;
    obj->priority = obj->base_priority = title_process.base_priority;
    obj->suspend_count = suspended;
    obj->id = id;
    obj->start_address = start;
    obj->create_time = xbox_system_time();
    obj->exit_status = 0x103; /* STATUS_PENDING */
    tls->object_header.type = &thread_type;
    tls->object_header.handles = has_handle;
    tls->object_header.pointers = 1 + has_handle; /* executing thread + handle */
}

/* Called with interrupts disabled, before releasing either stack. */
static void thread_exited(struct xbe_tls *tls, uint32_t status)
{
    struct title_thread *obj = &tls->object;
    obj->exit_status = status;
    obj->exit_time = xbox_system_time();
    suspended_tasks &= ~(1u << sched_current_id());
    obj->terminated = 1;
    obj->state = 4; /* Terminated */
    obj->tls = obj->stack_base = obj->stack_limit = obj->kernel_stack = NULL;
    xbox_ke_signal_object(obj);
    tls->object_header.pointers--;
}

void xbox_threads_begin(uint32_t base, uint32_t size, uint32_t tls,
                        struct xbe_tls *initial, uint32_t entry)
{
    image_base = base;
    image_size = size;
    tls_directory = tls;
    launch_task = sched_current_id();
    launch_thread = initial;
    thread_type.allocate = xbox_export_address(15);
    thread_type.free = xbox_export_address(17);
    title_process.base_priority = SCHED_TITLE_PRIORITY;
    title_process.ready_list[0] = title_process.ready_list[1] = (uintptr_t)title_process.ready_list;
    title_process.thread_list[0] = title_process.thread_list[1] = (uintptr_t)title_process.thread_list;
    init_thread_object(initial, THREAD_HANDLE | INITIAL_THREAD_BIT, entry, false, false);
    initial->object.state = 2; /* Running */
    sched_set_priority(launch_task, SCHED_TITLE_PRIORITY);
    closing = false;
    suspended_tasks = 0;
    active = true;
}

uint32_t xbox_threads_run(uint32_t entry, void *top, uint32_t fs)
{
    uint32_t status = xbe_call_on_stack(entry, top, fs, &launch_stack, NULL);
    launch_stack = NULL;
    return status;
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
    uint32_t flags = cpu_irq_save();
    while (!closing && worker->tls.object.suspend_count) {
        sched_block(&worker->tls.object.suspend_count, SCHED_FOREVER);
    }
    worker->tls.object.state = 2;
    cpu_irq_restore(flags);
    uint32_t status = 0;
    if (!closing) {
        status = xbe_call_on_stack((uintptr_t)worker_entry, worker->tls.stack_top,
                                   worker->tls.selector, &worker->kernel_stack, worker);
    }
    static unsigned exits_logged;
    if (exits_logged++ < 64) {
        kprintf("  [kernel] thread %08x (start %08x, task %u) exited with %08x\n",
                worker->handle, (uint32_t)worker->start, worker->task, status);
    }
    xbox_sync_thread_exit();
    flags = cpu_irq_save();
    thread_exited(&worker->tls, status);
    xbe_tls_release(&worker->tls);
    mm_free_pages_later(worker->stack, worker->pages);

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
            "suspended=%u debugger=%u system=%08x -> %08x handle=%08x task %u\n",
            (uint32_t)start, extension, stack_size, tls_size, suspended, debugger,
            (uint32_t)system, status, handle && !status ? *handle : 0,
            handle && !status ? workers[*handle & (WORKER_SLOTS - 1)].task : 0);
    return status;
}

static uint32_t create_thread_inner(uint32_t *handle, uint32_t extension,
                                    uint32_t stack_size, uint32_t tls_size,
                                    uint32_t *id, start_routine start, void *arg,
                                    uint8_t suspended, uint8_t debugger,
                                    system_routine system)
{
    if (extension || debugger) {
        return STATUS_NOT_SUPPORTED;
    }
    if (!handle || !start || tls_size > MAX_TLS_REQUEST) {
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
           (workers[slot].running || workers[slot].tls.object_header.pointers)) {
        slot++;
    }
    uint32_t result = STATUS_INSUFFICIENT_RESOURCES;
    if (slot < sizeof(workers) / sizeof(workers[0])) {
        struct worker *worker = &workers[slot];
        uint32_t pages = 2 + ((uint64_t)stack_size + MM_PAGE_SIZE - 1) / MM_PAGE_SIZE;
        uint8_t *stack = mm_alloc_kernel_pages(pages);
        if (stack) {
            *worker = (struct worker){
                .stack = stack, .pages = pages, .start = start, .system = system,
                .argument = arg, .running = true,
            };
            if (xbe_tls_prepare(&worker->tls, image_base, image_size, tls_directory,
                                stack, stack + pages * MM_PAGE_SIZE, slot + 1,
                                tls_size) == XBE_OK &&
                sched_create_behind_current(run_worker, worker, &worker->task,
                                            SCHED_TITLE_PRIORITY) == 0) {
                apc_count[worker->task] = 0;
                worker->handle = THREAD_HANDLE | ((++generation & 0x7ffffu) << WORKER_GENERATION_SHIFT) | slot;
                init_thread_object(&worker->tls, worker->handle, (uintptr_t)start,
                                   suspended != 0, true);
                worker->tls.object.state = suspended ? 5 : 1; /* Waiting or Ready */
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

/* Crash report: each title thread slot still in use. */
void xbox_threads_report(void)
{
    kprintf("  [kernel] title threads (launch thread is task %u):\n", launch_task);
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
        const struct worker *w = &workers[i];
        if (!w->running && !w->tls.object_header.pointers) {
            continue;
        }
        kprintf("  [kernel]   %08x start %08x task %u: %s, state %u, suspend %u, "
                "handles %u, references %u\n", w->handle, (uint32_t)w->start,
                w->task, w->running ? "running" : "exited", w->tls.object.state,
                w->tls.object.suspend_count, w->tls.object_header.handles,
                w->tls.object_header.pointers);
    }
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

static void **title_stack_for_task(unsigned task)
{
    if (task == launch_task) {
        return &launch_stack;
    }
    for (unsigned i = 0; i < WORKER_SLOTS; i++) {
        if (workers[i].running && workers[i].task == task) {
            return &workers[i].kernel_stack;
        }
    }
    return NULL;
}

void xbox_threads_request_reboot(void)
{
    uint32_t flags = cpu_irq_save();
    closing = true;
    if (launch_thread) {
        sched_wake(&launch_thread->object.suspend_count, UINT32_MAX);
    }
    for (unsigned i = 0; i < WORKER_SLOTS; i++) {
        if (workers[i].running) {
            sched_wake(&workers[i].tls.object.suspend_count, UINT32_MAX);
        }
    }
    cpu_irq_restore(flags);
}

void xbox_threads_check_reboot(void)
{
    if (closing && active) {
        void **stack = title_stack_for_task(sched_current_id());
        if (stack && *stack) {
            xbe_return_to_kernel(*stack, 0);
        }
    }
}

/* A top-level guest wait owns no firmware I/O locks. Its abandoned wait
 * state is reclaimed by title teardown after every worker has exited. */
bool xbox_threads_reboot_checkpoint(unsigned task, struct isr_frame *frame,
                                    bool waiting)
{
    if (!closing || !active || !waiting || !xbox_trace_top_level_wait(task)) {
        return false;
    }
    void **stack = title_stack_for_task(task);
    if (!stack || !*stack) {
        return false;
    }
    frame->eip = (uintptr_t)xbox_threads_check_reboot;
    return true;
}

bool xbox_thread_close(uint32_t handle, uint32_t *status)
{
    if ((handle & WORKER_HANDLE_MASK) != THREAD_HANDLE) {
        return false;
    }
    uint32_t flags = cpu_irq_save();
    struct worker *worker = &workers[handle & (WORKER_SLOTS - 1)];
    *status = STATUS_INVALID_HANDLE;
    if (worker->handle == handle) {
        if (worker->tls.object_header.handles > 1) {
            worker->tls.object_header.handles--;   /* a duplicate */
        } else {
            worker->handle = 0;
            worker->tls.object_header.handles = 0;
            worker->tls.object_header.pointers--;
        }
        *status = 0;
    }
    cpu_irq_restore(flags);
    return true;
}

/* Call with interrupts disabled. A handle may outlive its running task. */
static struct xbe_tls *thread_by_handle(uint32_t handle)
{
    if (handle == CURRENT_THREAD) {
        unsigned task = sched_current_id();
        if (launch_thread && task == launch_task) {
            return launch_thread;
        }
        for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
            if (workers[i].running && workers[i].task == task) {
                return &workers[i].tls;
            }
        }
    } else if ((handle & WORKER_HANDLE_MASK) == THREAD_HANDLE) {
        struct worker *w = &workers[handle & (WORKER_SLOTS - 1)];
        if (w->handle == handle) {
            return &w->tls;
        }
    }
    return NULL;
}

static struct xbe_tls *thread_by_object(void *object, unsigned *task)
{
    if (launch_thread && &launch_thread->object == object) {
        *task = launch_task;
        return launch_thread;
    }
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
        struct worker *w = &workers[i];
        if (&w->tls.object == object && w->tls.object_header.pointers) {
            *task = w->task;
            return &w->tls;
        }
    }
    return NULL;
}

uint32_t xbox_thread_reference(uint32_t handle, void *type, void **object)
{
    if (!mm_ram_range_writable((uintptr_t)object, sizeof(*object))) {
        return STATUS_ACCESS_VIOLATION;
    }
    uint32_t flags = cpu_irq_save();
    struct xbe_tls *tls = thread_by_handle(handle);
    uint32_t status = STATUS_INVALID_HANDLE;
    *object = NULL;
    if (tls) {
        status = STATUS_OBJECT_TYPE_MISMATCH;
        if (!type || type == &thread_type) {
            tls->object_header.pointers++;
            *object = &tls->object;
            status = 0;
        }
    }
    cpu_irq_restore(flags);
    return status;
}

void xbox_thread_dereference(void *object)
{
    uint32_t flags = cpu_irq_save();
    unsigned task;
    struct xbe_tls *tls = thread_by_object(object, &task);
    if (tls && tls->object_header.pointers >
               tls->object_header.handles + !tls->object.terminated) {
        tls->object_header.pointers--;
    }
    cpu_irq_restore(flags);
}

/* The scheduler task of a thread handle (or the current thread). */
static bool handle_task(uint32_t handle, unsigned *task)
{
    if (handle == CURRENT_THREAD) {
        *task = sched_current_id();
        return *task < SCHED_TASK_COUNT;
    }
    if ((handle & WORKER_HANDLE_MASK) == THREAD_HANDLE) {
        struct worker *worker = &workers[handle & (WORKER_SLOTS - 1)];
        if (worker->handle == handle && worker->running) {
            *task = worker->task;
            return true;
        }
    }
    return false;
}

/* Guest code can stop at a timer interrupt or at the outer kernel return.
 * Let an in-flight firmware call finish so a suspended task cannot hold
 * a firmware lock that another thread needs. */
bool xbox_thread_suspended(unsigned task)
{
    return !closing && (suspended_tasks & (1u << task));
}

void xbox_threads_check_suspend(void)
{
    if (!xbox_thread_suspended(sched_current_id())) {
        return;
    }
    struct xbe_tls *tls = thread_by_handle(CURRENT_THREAD);
    if (tls) {
        tls->object.state = 5; /* Waiting */
        while (!closing && tls->object.suspend_count) {
            sched_block(&tls->object.suspend_count, SCHED_FOREVER);
        }
        tls->object.state = 2; /* Running */
        xbox_threads_check_reboot();
    }
}

static uint32_t STDCALL suspend_thread(uint32_t handle, uint32_t *previous)
{
    if (previous && !mm_ram_range_writable((uintptr_t)previous, sizeof(*previous))) {
        return STATUS_ACCESS_VIOLATION;
    }
    uint32_t flags = cpu_irq_save();
    struct xbe_tls *tls = thread_by_handle(handle);
    unsigned task;
    uint32_t status = STATUS_INVALID_HANDLE;
    if (tls) {
        uint8_t *count = &tls->object.suspend_count;
        if (tls->object.terminated) {
            status = STATUS_THREAD_IS_TERMINATING;
        } else if (*count == MAX_SUSPEND_COUNT) {
            status = STATUS_SUSPEND_COUNT_EXCEEDED;
        } else if (handle_task(handle, &task)) {
            if (previous) {
                *previous = *count;
            }
            ++*count;
            suspended_tasks |= 1u << task;
            status = 0;
        }
    }
    cpu_irq_restore(flags);
    return status;
}

static uint32_t STDCALL resume_thread(uint32_t handle, uint32_t *previous)
{
    if (previous && !mm_ram_range_writable((uintptr_t)previous, sizeof(*previous))) {
        return STATUS_ACCESS_VIOLATION;
    }
    uint32_t flags = cpu_irq_save();
    struct xbe_tls *tls = thread_by_handle(handle);
    if (tls) {
        uint8_t *count = &tls->object.suspend_count;
        if (previous) {
            *previous = *count;
        }
        if (*count && !--*count) {
            unsigned task;
            if (handle_task(handle, &task)) {
                suspended_tasks &= ~(1u << task);
            }
            if (sched_wake(count, 1)) {
                tls->object.state = 1;
            }
        }
    }
    cpu_irq_restore(flags);
    return tls ? 0 : STATUS_INVALID_HANDLE;
}

static int32_t base_priority_increment(const struct title_thread *obj)
{
    return obj->saturation ? 16 * obj->saturation :
                             obj->base_priority - title_process.base_priority;
}

static int32_t STDCALL query_base_priority(struct title_thread *obj)
{
    uint32_t flags = cpu_irq_save();
    unsigned task;
    int32_t priority = thread_by_object(obj, &task) ? base_priority_increment(obj) : 0;
    cpu_irq_restore(flags);
    return priority;
}

static int32_t STDCALL set_base_priority(struct title_thread *obj, int32_t increment)
{
    uint32_t flags = cpu_irq_save();
    unsigned task;
    int32_t previous = 0;
    if (thread_by_object(obj, &task)) {
        int base = title_process.base_priority;
        previous = base_priority_increment(obj);
        obj->saturation = increment >= 16 ? 1 : increment <= -16 ? -1 : 0;
        /* A variable-priority process has thread priorities 1 through 15. */
        int priority = increment >= 15 - base ? 15 :
                       increment <= 1 - base ? 1 : base + increment;
        obj->priority = obj->base_priority = priority;
        if (!obj->terminated) {
            sched_set_priority(task, priority);
        }
    }
    cpu_irq_restore(flags);
    return previous;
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
    if (xbox_sync_wait(handle, ms, &status) || xbox_disc_wait(handle, ms, &status)) {
        return status;
    }
    if ((handle & WORKER_HANDLE_MASK) != THREAD_HANDLE) {
        return STATUS_INVALID_HANDLE;
    }

    uint32_t flags = cpu_irq_save();
    struct worker *worker = &workers[handle & (WORKER_SLOTS - 1)];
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

static uint32_t wait_multiple_handles(uint32_t count, const uint32_t *handles,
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
            if ((handle & WORKER_HANDLE_MASK) == THREAD_HANDLE) {
                const struct worker *worker = &workers[handle & (WORKER_SLOTS - 1)];
                if (worker->handle != handle) {
                    cpu_irq_restore(flags);
                    return STATUS_INVALID_HANDLE;
                }
                available = !worker->running;
            } else if (!xbox_sync_wait_ready(handle, &available) &&
                       !xbox_disc_wait_ready(handle, &available)) {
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

/* Address a waiter on the handle blocks on, for the wait trace. */
static const void *handle_wait_key(uint32_t handle)
{
    if ((handle & WORKER_HANDLE_MASK) == THREAD_HANDLE) {
        return &workers[handle & (WORKER_SLOTS - 1)];
    }
    return xbox_sync_wait_key(handle);
}

/* A KeSetEvent(Wait=TRUE) before a wait that isn't a KeWait* leaves
 * interrupts disabled; give the caller its interrupt state back. */
static void drop_wait_flags(void)
{
    cpu_irq_restore(xbox_sync_take_wait_flags(cpu_irq_save()));
}

static uint32_t STDCALL wait_multiple(uint32_t count, const uint32_t *handles,
                                      uint32_t wait_type, int8_t mode,
                                      uint8_t alertable, const int64_t *time)
{
    drop_wait_flags();
    if (handles && count && count <= 64) {
        const void *keys[8];
        uint32_t n = count < 8 ? count : 8;
        uint32_t flags = cpu_irq_save();
        for (uint32_t i = 0; i < n; i++) {
            keys[i] = handle_wait_key(handles[i]);
        }
        cpu_irq_restore(flags);
        wait_trace_poll_begin(keys, n, 235);
    }
    uint32_t status = wait_multiple_handles(count, handles, wait_type, mode,
                                            alertable, time);
    wait_trace_poll_end();
    return status;
}

static uint32_t STDCALL wait_single_ex(uint32_t handle, int8_t mode,
                                       uint8_t alertable, const int64_t *time)
{
    drop_wait_flags();
    uint32_t status = wait_thread(handle, mode, alertable, time);
    if (status == STATUS_INVALID_HANDLE) {
        xbox_trace_invalid_wait(handle);
    }
    return status;
}

static uint32_t STDCALL wait_thread_default(uint32_t handle, uint8_t alertable,
                                            const int64_t *time)
{
    drop_wait_flags();
    return wait_thread(handle, 0, alertable, time);
}

/* NtDuplicateObject. Thread and synchronisation handles are counted
 * opens of one handle value, so the duplicate is the same value and each
 * NtClose drops one open. NtCurrentThread() becomes the worker's handle. */
#define DUPLICATE_CLOSE_SOURCE 1u
static uint32_t STDCALL duplicate_object(uint32_t source, uint32_t *target,
                                         uint32_t options)
{
    if (!target) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t flags = cpu_irq_save();
    uint32_t handle = source;
    if (source == CURRENT_THREAD) {
        handle = 0;
        unsigned task = sched_current_id();
        for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
            if (workers[i].running && workers[i].task == task) {
                handle = workers[i].handle;
            }
        }
    }
    uint32_t status = STATUS_INVALID_HANDLE;
    if ((handle & WORKER_HANDLE_MASK) == THREAD_HANDLE && handle &&
        workers[handle & (WORKER_SLOTS - 1)].handle == handle) {
        if (!(options & DUPLICATE_CLOSE_SOURCE) || source == CURRENT_THREAD) {
            workers[handle & (WORKER_SLOTS - 1)].tls.object_header.handles++;
        }
        *target = handle;
        status = 0;
    } else if (xbox_sync_duplicate(handle)) {
        *target = handle;
        status = 0;
        if (options & DUPLICATE_CLOSE_SOURCE) {
            uint32_t ignored;
            xbox_sync_close(handle, &ignored);
        }
    }
    cpu_irq_restore(flags);
    if (status) {
        static unsigned reported;
        if (reported++ < 8) {
            kprintf("  [kernel] NtDuplicateObject %08x options %x: not a thread "
                    "or synchronisation handle -> %08x\n", source, options, status);
        }
    }
    return status;
}

/* NtSignalAndWaitForSingleObjectEx. On one CPU nothing runs between the
 * signal and the start of the wait unless the signal wakes a thread of
 * higher priority, which is what the real kernel does too. */
static uint32_t STDCALL signal_and_wait(uint32_t signal_handle, uint32_t wait_handle,
                                        int8_t mode, uint8_t alertable,
                                        const int64_t *time)
{
    drop_wait_flags();
    uint32_t status = xbox_sync_signal(signal_handle);
    if (status) {
        return status;
    }
    return wait_thread(wait_handle, mode, alertable, time);
}

void xbox_threads_finish(uint32_t exit_status, void *stack, uint32_t pages)
{
    xbox_sync_thread_exit();
    uint32_t flags = cpu_irq_save();
    /* The launcher is back on the kernel stack. Its FS descriptor still
     * serves callbacks, so point FS:[4] at the live TLS vector before
     * retiring the title stack, which can be several MiB. */
    struct title_pcr *pcr = xbe_tls_pcr(launch_thread->selector);
    pcr->stack_base = launch_thread->stack_top = launch_thread->object.tls;
    pcr->stack_limit = NULL;
    thread_exited(launch_thread, exit_status);
    mm_free_pages_later(stack, pages);
    sched_set_priority(launch_task, SCHED_KERNEL_PRIORITY);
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
        workers[i].tls.object_header.pointers = 0;
    }
    active = false;
    launch_stack = NULL;
    launch_thread = NULL;
    cpu_irq_restore(flags);
}

uint32_t xbox_thread_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 124: return (uintptr_t)query_base_priority;
    case 143: return (uintptr_t)set_base_priority;
    case 224: return (uintptr_t)resume_thread;
    case 233: return (uintptr_t)wait_thread_default;
    case 197: return (uintptr_t)duplicate_object;
    case 230: return (uintptr_t)signal_and_wait;
    case 231: return (uintptr_t)suspend_thread;
    case 234: return (uintptr_t)wait_single_ex;
    case 235: return (uintptr_t)wait_multiple;
    case 255: return (uintptr_t)create_thread;
    case 258: return (uintptr_t)terminate_thread;
    case 259: return (uintptr_t)&thread_type;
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
