/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox dispatcher and critical section ABI from nxdk xboxkrnl.h/xboxdef.h. */
#include "xbox-sync.h"
#include "cpu.h"
#include "kapi.h"
#include "mm.h"
#include "sched.h"
#include "timer.h"
#include "wait-trace.h"
#include "xbox-thread.h"
#include "xbox-timer.h"
#include "xbox-kernel.h"
#include <stddef.h>

#define STDCALL __attribute__((stdcall))
#define SYNC_HANDLE 0x53000000u
#define STATUS_INVALID_HANDLE 0xc0000008u
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_INSUFFICIENT_RESOURCES 0xc000009au
#define STATUS_MUTANT_NOT_OWNED 0xc0000046u
#define STATUS_TIMEOUT 0x102u
#define STATUS_USER_APC 0xc0u
#define STATUS_ABANDONED 0x80u
#define STATUS_SEMAPHORE_LIMIT_EXCEEDED 0xc0000047u
#define STATUS_OBJECT_TYPE_MISMATCH 0xc0000024u
#define STATUS_ACCESS_VIOLATION 0xc0000005u
#define SYNC_BUCKETS 128

struct object_attributes {
    uint32_t root;
    const void *name;
    uint32_t flags;
};

enum sync_type { SYNC_EVENT, SYNC_MUTANT, SYNC_SEMAPHORE, SYNC_TIMER };

struct sync_object {
    struct sync_object *next;
    uint32_t handle, references, opens;
    enum sync_type type;
    bool abandoned, closed;
    union {
        struct ktimer timer;
        struct kapi_event event;
        struct kapi_mutex mutant;
        struct kapi_semaphore semaphore;
    };
};
static struct sync_object *objects[SYNC_BUCKETS];
static uint32_t generation;
static uint32_t wait_flags[SCHED_TASK_COUNT];

/* Handles remain unique while an object is live, including while a waiter
 * holds the final reference after NtClose. IRQs protect all bucket links. */
static struct sync_object **object_link(uint32_t handle)
{
    struct sync_object **link = &objects[(handle >> 2) % SYNC_BUCKETS];
    while (*link && (*link)->handle != handle) {
        link = &(*link)->next;
    }
    return link;
}

static struct sync_object *find_object(uint32_t handle)
{
    struct sync_object *object = *object_link(handle);
    return object && !object->closed ? object : NULL;
}

static void drop_reference(struct sync_object *object)
{
    if (--object->references == 0) {
        if (object->type == SYNC_TIMER) {
            ke_cancel_timer(&object->timer);
        }
        *object_link(object->handle) = object->next;
        kapi_free(object);
    }
}

static uint32_t create_object(uint32_t *handle, const struct object_attributes *attr,
                              enum sync_type type, bool automatic, uint32_t initial,
                              uint32_t maximum)
{
    if (!handle) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Names are accepted and not recorded: a title is the only process,
     * so nothing else can open the object by name. */
    (void)attr;
    uint32_t flags = cpu_irq_save();
    struct sync_object *object = kapi_alloc_zeroed(sizeof(*object));
    if (!object) {
        cpu_irq_restore(flags);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    struct sync_object **link;
    do {
        object->handle = SYNC_HANDLE | ((++generation << 2) & 0x00ffffffu);
        link = object_link(object->handle);
    } while (*link);
    object->references = 1; /* Open handle; pending waits take their own reference. */
    object->opens = 1;      /* NtDuplicateObject returns the same handle again. */
    object->type = type;
    if (type == SYNC_EVENT) {
        kapi_event_init(&object->event, automatic);
        object->event.signaled = initial != 0;
    } else if (type == SYNC_TIMER) {
        ke_initialize_timer_ex(&object->timer, automatic);
    } else if (type == SYNC_SEMAPHORE) {
        kapi_semaphore_init(&object->semaphore, initial, maximum);
    } else if (initial) {
        kapi_mutex_lock(&object->mutant, 0);
    }
    *link = object;
    *handle = object->handle;
    cpu_irq_restore(flags);
    return 0;
}

static uint32_t STDCALL create_event(uint32_t *handle,
                                     const struct object_attributes *attr,
                                     uint32_t type, uint8_t initial)
{
    return type > 1 ? STATUS_INVALID_PARAMETER :
           create_object(handle, attr, SYNC_EVENT, type == 1, initial != 0, 0);
}

static uint32_t STDCALL create_timer(uint32_t *handle, const struct object_attributes *attr,
                                     uint32_t type)
{
    if (!mm_ram_range_writable((uintptr_t)handle, sizeof(*handle))) {
        return STATUS_ACCESS_VIOLATION;
    }
    return type > 1 ? STATUS_INVALID_PARAMETER :
           create_object(handle, attr, SYNC_TIMER, type == 1, 0, 0);
}

static uint32_t STDCALL set_timer(uint32_t handle, const int64_t *due, uint32_t apc,
                                  int8_t mode, uint32_t context, uint8_t resume,
                                  int32_t period, uint8_t *previous)
{
    (void)context;
    (void)resume;
    if (period < 0 || mode < 0 || mode > 1) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!mm_ram_range_present((uintptr_t)due, sizeof(*due)) ||
        (previous && !mm_ram_range_writable((uintptr_t)previous, sizeof(*previous)))) {
        return STATUS_ACCESS_VIOLATION;
    }
    if (apc) {
        return STATUS_NOT_SUPPORTED;
    }
    uint32_t flags = cpu_irq_save(), status = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_TIMER) {
        uint64_t when = (uint64_t)*due;
        uint8_t state = object->timer.header.signal_state != 0;
        ke_set_timer_ex(&object->timer, (uint32_t)when, (int32_t)(when >> 32), period, NULL);
        status = object->timer.header.inserted ? 0 : STATUS_INSUFFICIENT_RESOURCES;
        if (!status && previous) {
            *previous = state;
        }
    } else if (object) {
        status = STATUS_OBJECT_TYPE_MISMATCH;
    }
    cpu_irq_restore(flags);
    return status;
}

static uint32_t STDCALL cancel_timer(uint32_t handle, uint8_t *current)
{
    if (current && !mm_ram_range_writable((uintptr_t)current, sizeof(*current))) {
        return STATUS_ACCESS_VIOLATION;
    }
    uint32_t flags = cpu_irq_save(), status = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_TIMER) {
        ke_cancel_timer(&object->timer);
        if (current) {
            *current = object->timer.header.signal_state != 0;
        }
        status = 0;
    } else if (object) {
        status = STATUS_OBJECT_TYPE_MISMATCH;
    }
    cpu_irq_restore(flags);
    return status;
}

struct timer_information { int64_t remaining; uint8_t signaled; };

static uint32_t STDCALL query_timer(uint32_t handle, struct timer_information *out)
{
    if (!mm_ram_range_writable((uintptr_t)out, sizeof(*out))) {
        return STATUS_ACCESS_VIOLATION;
    }
    uint32_t flags = cpu_irq_save(), status = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_TIMER) {
        out->remaining = xbox_timer_remaining(&object->timer);
        out->signaled = object->timer.header.signal_state != 0;
        status = 0;
    } else if (object) {
        status = STATUS_OBJECT_TYPE_MISMATCH;
    }
    cpu_irq_restore(flags);
    return status;
}

static uint32_t STDCALL create_mutant(uint32_t *handle,
                                      const struct object_attributes *attr,
                                      uint8_t initial)
{
    return create_object(handle, attr, SYNC_MUTANT, false, initial != 0, 0);
}

/* NtCreateSemaphore and NtReleaseSemaphore (nxdk xboxkrnl.h). */
static uint32_t STDCALL create_semaphore(uint32_t *handle,
                                         const struct object_attributes *attr,
                                         int32_t initial, int32_t maximum)
{
    if (maximum <= 0 || initial < 0 || initial > maximum) {
        return STATUS_INVALID_PARAMETER;
    }
    return create_object(handle, attr, SYNC_SEMAPHORE, false,
                         (uint32_t)initial, (uint32_t)maximum);
}

static uint32_t STDCALL release_semaphore(uint32_t handle, int32_t count,
                                          int32_t *previous)
{
    if (count <= 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (previous && !mm_ram_range_writable((uintptr_t)previous, sizeof(*previous))) {
        return STATUS_ACCESS_VIOLATION;
    }
    uint32_t flags = cpu_irq_save(), result = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_SEMAPHORE) {
        int32_t before = (int32_t)object->semaphore.count;
        result = STATUS_SEMAPHORE_LIMIT_EXCEEDED;
        if (kapi_semaphore_release(&object->semaphore, (uint32_t)count)) {
            if (previous) {
                *previous = before;
            }
            result = 0;
        }
        wait_trace(WT_SIGNAL, &object->semaphore, object->semaphore.count, 222);
    } else if (object) {
        result = STATUS_OBJECT_TYPE_MISMATCH;
    }
    cpu_irq_restore(flags);
    return result;
}

struct semaphore_information { int32_t current, maximum; };

static uint32_t STDCALL query_semaphore(uint32_t handle, struct semaphore_information *out)
{
    if (!mm_ram_range_writable((uintptr_t)out, sizeof(*out))) {
        return STATUS_ACCESS_VIOLATION;
    }
    uint32_t flags = cpu_irq_save(), result = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_SEMAPHORE) {
        *out = (struct semaphore_information){ object->semaphore.count, object->semaphore.max };
        result = 0;
    } else if (object) {
        result = STATUS_OBJECT_TYPE_MISMATCH;
    }
    cpu_irq_restore(flags);
    return result;
}

static uint32_t STDCALL set_event(uint32_t handle, int32_t *previous)
{
    uint32_t flags = cpu_irq_save(), result = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_EVENT) {
        if (previous) {
            *previous = object->event.signaled;
        }
        unsigned woken = sched_wake(&object->event,
                                    object->event.auto_reset ? 1 : UINT32_MAX);
        object->event.signaled = !object->event.auto_reset || !woken;
        wait_trace(WT_SIGNAL, &object->event, object->event.signaled,
                   225 | woken << 16);
        result = 0;
    }
    cpu_irq_restore(flags);
    return result;
}

/* NtPulseEvent: release the waiters an event set would release, then
 * leave the event not signalled. */
static uint32_t STDCALL pulse_event(uint32_t handle, int32_t *previous)
{
    uint32_t flags = cpu_irq_save(), result = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_EVENT) {
        if (previous) {
            *previous = object->event.signaled;
        }
        unsigned woken = sched_wake(&object->event,
                                    object->event.auto_reset ? 1 : UINT32_MAX);
        object->event.signaled = 0;
        wait_trace(WT_SIGNAL, &object->event, 1, 205 | woken << 16);
        result = 0;
    }
    cpu_irq_restore(flags);
    return result;
}

static uint32_t STDCALL clear_event(uint32_t handle)
{
    uint32_t flags = cpu_irq_save(), result = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_EVENT) {
        wait_trace(WT_RESET, &object->event, object->event.signaled, 186);
        kapi_event_reset(&object->event);
        result = 0;
    }
    cpu_irq_restore(flags);
    return result;
}

static uint32_t STDCALL release_mutant(uint32_t handle, int32_t *previous)
{
    uint32_t flags = cpu_irq_save(), result = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_MUTANT) {
        int32_t before = 1 - (int32_t)object->mutant.depth;
        result = STATUS_MUTANT_NOT_OWNED;
        if (object->mutant.owner == sched_current_id() + 1 &&
            object->mutant.depth) {
            if (--object->mutant.depth == 0) {
                /* Reserve ownership for the woken waiter before this thread
                 * can take the mutex again. Its acquire raises depth to one. */
                object->mutant.owner = sched_wake_one_owner(&object->mutant);
            }
            if (previous) {
                *previous = before;
            }
            result = 0;
            wait_trace(WT_SIGNAL, &object->mutant, !object->mutant.depth, 221);
        }
    }
    cpu_irq_restore(flags);
    return result;
}

bool xbox_sync_close(uint32_t handle, uint32_t *status)
{
    if ((handle & 0xff000000u) != SYNC_HANDLE) {
        return false;
    }
    uint32_t flags = cpu_irq_save();
    struct sync_object *object = find_object(handle);
    *status = STATUS_INVALID_HANDLE;
    if (object) {
        object->closed = --object->opens == 0;
        drop_reference(object);
        *status = 0;
    }
    cpu_irq_restore(flags);
    return true;
}

bool xbox_sync_duplicate(uint32_t handle)
{
    uint32_t flags = cpu_irq_save();
    struct sync_object *object = (handle & 0xff000000u) == SYNC_HANDLE ?
                                 find_object(handle) : NULL;
    if (object) {
        object->opens++;
        object->references++;
    }
    cpu_irq_restore(flags);
    return object != NULL;
}

/* The address a waiter on this handle blocks on, for the wait trace. */
const void *xbox_sync_wait_key(uint32_t handle)
{
    struct sync_object *object = find_object(handle);
    if (!object) {
        return (const void *)(uintptr_t)handle;
    }
    return object->type == SYNC_TIMER ? (const void *)&object->timer :
           object->type == SYNC_EVENT ? (const void *)&object->event :
           object->type == SYNC_SEMAPHORE ? (const void *)&object->semaphore :
           (const void *)&object->mutant;
}

/* NtSignalAndWaitForSingleObjectEx: the signal half. */
uint32_t xbox_sync_signal(uint32_t handle)
{
    struct sync_object *object = find_object(handle);
    if ((handle & 0xff000000u) != SYNC_HANDLE || !object) {
        return STATUS_INVALID_HANDLE;
    }
    int32_t previous;
    switch (object->type) {
    case SYNC_TIMER:
        return STATUS_OBJECT_TYPE_MISMATCH;
    case SYNC_EVENT:
        return set_event(handle, &previous);
    case SYNC_SEMAPHORE:
        return release_semaphore(handle, 1, &previous);
    default:
        return release_mutant(handle, &previous);
    }
}

/* Probe without consuming a signal. Caller holds interrupts disabled. */
bool xbox_sync_wait_ready(uint32_t handle, bool *ready)
{
    struct sync_object *object = find_object(handle);
    if (!object) {
        return false;
    }
    *ready = object->type == SYNC_TIMER ? object->timer.header.signal_state > 0 :
             object->type == SYNC_EVENT ? object->event.signaled :
             object->type == SYNC_SEMAPHORE ? object->semaphore.count > 0 :
             !object->mutant.owner ||
             object->mutant.owner == sched_current_id() + 1;
    return true;
}

bool xbox_sync_wait(uint32_t handle, uint32_t timeout, uint32_t *status)
{
    if ((handle & 0xff000000u) != SYNC_HANDLE) {
        return false;
    }
    uint32_t flags = xbox_sync_take_wait_flags(cpu_irq_save());
    struct sync_object *object = find_object(handle);
    *status = STATUS_INVALID_HANDLE;
    if (object) {
        object->references++;
        if (object->type == SYNC_TIMER) {
            int64_t relative = -(int64_t)timeout * 10000;
            *status = xbox_ke_wait(&object->timer, timeout == KAPI_WAIT_FOREVER ? NULL : &relative);
        } else if (object->type == SYNC_EVENT) {
            struct kapi_event *event = &object->event;
            if (event->signaled) {
                if (event->auto_reset) {
                    event->signaled = 0;
                }
                *status = 0;
            } else {
                *status = timeout && sched_block(event, timeout) == SCHED_WOKEN ?
                          0 : STATUS_TIMEOUT;
            }
        } else if (object->type == SYNC_SEMAPHORE) {
            *status = kapi_semaphore_wait(&object->semaphore, timeout) ?
                      0 : STATUS_TIMEOUT;
        } else if (!kapi_mutex_lock(&object->mutant, timeout)) {
            *status = STATUS_TIMEOUT;
        } else {
            *status = object->abandoned ? STATUS_ABANDONED : 0;
            object->abandoned = false;
        }
        wait_trace(WT_DONE, xbox_sync_wait_key(handle), *status, 233);
        drop_reference(object);
    }
    cpu_irq_restore(flags);
    return true;
}

/* Public KEVENT is a dispatcher header. Keep its wait state in the
 * caller's object and let the existing scheduler hold the waiter list. */
struct dispatcher_event {
    uint8_t type, absolute, size, inserted;
    int32_t signal;
    uintptr_t wait_next, wait_prev;
};

_Static_assert(sizeof(struct dispatcher_event) == 16, "Xbox KEVENT ABI");

static bool is_event(const struct dispatcher_event *event)
{
    return event && event->type <= 1 && event->size == sizeof(*event) / 4;
}

static void STDCALL initialize_event(struct dispatcher_event *event,
                                      uint32_t type, uint8_t initial)
{
    *event = (struct dispatcher_event){
        .type = type, .size = sizeof(*event) / 4, .signal = initial != 0,
        .wait_next = (uintptr_t)&event->wait_next,
        .wait_prev = (uintptr_t)&event->wait_next,
    };
}

static int32_t STDCALL signal_event(struct dispatcher_event *event,
                                    int32_t increment, uint8_t wait)
{
    (void)increment; /* Temporary wake-up boosts are not implemented. */
    uint32_t flags = cpu_irq_save();
    if (!is_event(event)) {
        cpu_irq_restore(flags);
        return 0;
    }
    int32_t previous = event->signal;
    unsigned woken = sched_wake(event, event->type ? 1 : UINT32_MAX);
    event->signal = !event->type || !woken;
    wait_trace(WT_SIGNAL, event, (uint32_t)event->signal, 145 | woken << 16);
    unsigned task = sched_current_id();
    if (wait && task) {
        /* The following KeWaitForSingleObject consumes this handoff
         * before it can block, as required by KeSetEvent(Wait=TRUE). */
        if (!wait_flags[task]) {
            wait_flags[task] = flags;
        }
    } else {
        cpu_irq_restore(flags);
    }
    return previous;
}

static int32_t STDCALL pulse_dispatcher_event(struct dispatcher_event *event,
                                              int32_t increment, uint8_t wait)
{
    (void)increment;
    (void)wait;
    uint32_t flags = cpu_irq_save();
    if (!is_event(event)) {
        cpu_irq_restore(flags);
        return 0;
    }
    int32_t previous = event->signal;
    unsigned woken = 0;
    if (!previous) {
        woken = sched_wake(event, event->type ? 1 : UINT32_MAX);
    }
    event->signal = 0;
    wait_trace(WT_SIGNAL, event, 1, 123 | woken << 16);
    cpu_irq_restore(flags);
    return previous;
}

static int32_t STDCALL reset_dispatcher_event(struct dispatcher_event *event)
{
    uint32_t flags = cpu_irq_save();
    int32_t previous = 0;
    if (is_event(event)) {
        previous = event->signal;
        event->signal = 0;
        wait_trace(WT_RESET, event, (uint32_t)previous, 138);
    }
    cpu_irq_restore(flags);
    return previous;
}

uint32_t xbox_sync_take_wait_flags(uint32_t flags)
{
    unsigned task = sched_current_id();
    if (wait_flags[task]) {
        flags = wait_flags[task];
        wait_flags[task] = 0;
    }
    return flags;
}

/* With interrupts off: take a signalled event. */
static bool take_event(struct dispatcher_event *event)
{
    if (event->signal <= 0) {
        return false;
    }
    if (event->type) {
        event->signal = 0;
    }
    return true;
}

static uint32_t STDCALL wait_dispatcher_event(struct dispatcher_event *event,
                                               uint32_t reason, int8_t mode,
                                               uint8_t alertable,
                                               const int64_t *time)
{
    (void)reason;
    uint32_t flags = xbox_sync_take_wait_flags(cpu_irq_save());
    unsigned task = sched_current_id();
    if (event && !is_event(event)) {
        /* Timers, semaphores and mutants: xbox-ke.c. */
        cpu_irq_restore(flags);
        return xbox_ke_wait(event, time);
    }
    if (!is_event(event) || mode < 0 || mode > 1) {
        cpu_irq_restore(flags);
        return STATUS_INVALID_PARAMETER;
    }

    uint32_t limit = xbox_timeout_ms(time);
    uint32_t start = timer_ticks();
    uint32_t result;
    for (;;) {
        if (take_event(event)) {
            result = 0;
            break;
        }
        uint32_t elapsed = timer_ticks() - start;
        if (limit != SCHED_FOREVER && elapsed >= limit) {
            result = STATUS_TIMEOUT;
            break;
        }
        uint32_t left = limit == SCHED_FOREVER ? SCHED_FOREVER : limit - elapsed;
        if (alertable) {
            /* Run queued APCs between short waits. */
            cpu_irq_restore(flags);
            bool apc = xbox_thread_alertable_sleep(0) == STATUS_USER_APC;
            flags = cpu_irq_save();
            if (apc) {
                result = STATUS_USER_APC;
                break;
            }
            if (take_event(event)) {
                result = 0;
                break;
            }
            if (left > 5) {
                left = 5;
            }
        }
        if (!task || !sched_running()) {
            /* Boot or idle context: let a tick pass and look again. */
            cpu_sti();
            cpu_hlt();
            cpu_cli();
        } else if (sched_block(event, left) == SCHED_WOKEN) {
            /* The waker handed the signal over (KeSetEvent left it
             * clear for a synchronization event). */
            result = 0;
            break;
        }
    }
    wait_trace(WT_DONE, event, result, 159);
    cpu_irq_restore(flags);
    return result;
}

void xbox_sync_thread_exit(void)
{
    uint32_t flags = cpu_irq_save();
    unsigned task = sched_current_id();
    if (wait_flags[task]) {
        flags = wait_flags[task];
        wait_flags[task] = 0;
    }
    uint32_t owner = task + 1;
    for (unsigned i = 0; i < SYNC_BUCKETS; i++) {
        for (struct sync_object *object = objects[i]; object; object = object->next) {
            if (object->type == SYNC_MUTANT && object->mutant.owner == owner) {
                object->abandoned = true;
                object->mutant.depth = 0;
                object->mutant.owner = sched_wake_one_owner(&object->mutant);
            }
        }
    }
    cpu_irq_restore(flags);
}

void xbox_sync_finish(void)
{
    /* xbox_threads_finish has joined every worker. */
    uint32_t flags = cpu_irq_save();
    for (unsigned i = 0; i < SYNC_BUCKETS; i++) {
        while (objects[i]) {
            struct sync_object *object = objects[i];
            objects[i] = object->next;
            if (object->type == SYNC_TIMER) {
                ke_cancel_timer(&object->timer);
            }
            kapi_free(object);
        }
    }
    cpu_irq_restore(flags);
}

struct critical_section {
    uint8_t type, absolute, size, inserted;
    int32_t signal;
    uintptr_t wait_next, wait_prev;
    int32_t locks, recursion;
    uintptr_t owner;
};

_Static_assert(sizeof(struct critical_section) == 28, "Xbox critical section ABI");

static uintptr_t thread_token(void)
{
    uint16_t selector;
    __asm__ volatile("mov %%fs,%0" : "=r"(selector));
    if (selector >= 0x18) {
        uintptr_t thread;
        __asm__ volatile("movl %%fs:0x28,%0" : "=r"(thread));
        return thread;
    }
    return sched_current_id() + 1;
}

static void STDCALL initialize_critical(struct critical_section *section)
{
    *section = (struct critical_section){
        .type = 1, .size = 4, .signal = 1, .locks = -1,
        .wait_next = (uintptr_t)&section->wait_next,
        .wait_prev = (uintptr_t)&section->wait_next,
    };
}

static void own_critical(struct critical_section *section, uintptr_t thread)
{
    section->owner = thread;
    section->recursion++;
    section->signal = 0;
}

static void STDCALL enter_critical(struct critical_section *section)
{
    uint32_t flags = cpu_irq_save();
    uintptr_t thread = thread_token();
    section->locks++;
    while (section->owner && section->owner != thread) {
        sched_block(section, SCHED_FOREVER);
    }
    own_critical(section, thread);
    cpu_irq_restore(flags);
}

static uint8_t STDCALL try_enter_critical(struct critical_section *section)
{
    uint32_t flags = cpu_irq_save();
    uintptr_t thread = thread_token();
    bool acquired = !section->owner || section->owner == thread;
    if (acquired) {
        section->locks++;
        own_critical(section, thread);
    }
    cpu_irq_restore(flags);
    return acquired;
}

static void release_critical(struct critical_section *section)
{
    section->locks--;
    if (--section->recursion == 0) {
        section->owner = 0;
        section->signal = 1;
        /* locks starts at -1 and includes acquisitions blocked above. */
        if (section->locks >= 0) {
            sched_wake(section, 1);
        }
    }
}

static void STDCALL leave_critical(struct critical_section *section)
{
    uint32_t flags = cpu_irq_save();
    if (section->owner == thread_token() && section->recursion > 0) {
        release_critical(section);
    }
    cpu_irq_restore(flags);
}

bool xbox_sync_try_fast_lock(uint32_t ordinal, void *address)
{
    struct critical_section *section = address;
    if (ordinal == 277 && section->locks == -1 && !section->owner) {
        section->locks++;
        own_critical(section, thread_token());
        return true;
    }
    if (ordinal == 294 && !section->locks && section->recursion == 1 &&
        section->owner == thread_token()) {
        release_critical(section);
        return true;
    }
    return false;
}

uint32_t xbox_sync_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 108: return (uintptr_t)initialize_event;
    case 123: return (uintptr_t)pulse_dispatcher_event;
    case 138: return (uintptr_t)reset_dispatcher_event;
    case 145: return (uintptr_t)signal_event;
    case 159: return (uintptr_t)wait_dispatcher_event;
    case 185: return (uintptr_t)cancel_timer;
    case 186: return (uintptr_t)clear_event;
    case 189: return (uintptr_t)create_event;
    case 192: return (uintptr_t)create_mutant;
    case 193: return (uintptr_t)create_semaphore;
    case 194: return (uintptr_t)create_timer;
    case 205: return (uintptr_t)pulse_event;
    case 214: return (uintptr_t)query_semaphore;
    case 216: return (uintptr_t)query_timer;
    case 221: return (uintptr_t)release_mutant;
    case 222: return (uintptr_t)release_semaphore;
    case 225: return (uintptr_t)set_event;
    case 229: return (uintptr_t)set_timer;
    case 277: return (uintptr_t)enter_critical;
    case 291: return (uintptr_t)initialize_critical;
    case 294: return (uintptr_t)leave_critical;
    case 306: return (uintptr_t)try_enter_critical;
    default: return 0;
    }
}

/* Set an event by handle (I/O completion for overlapped requests). */
uint32_t xbox_sync_set_event(uint32_t handle)
{
    return set_event(handle, NULL);
}
