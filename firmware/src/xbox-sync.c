/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox dispatcher and critical section ABI from nxdk xboxkrnl.h/xboxdef.h. */
#include "xbox-sync.h"
#include "xbox-apc.h"
#include "timer.h"
#include "cpu.h"
#include "kapi.h"
#include "sched.h"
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
#define STATUS_ABANDONED 0x80u

struct object_attributes {
    uint32_t root;
    const void *name;
    uint32_t flags;
};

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

/* Xbox OBJECT_TYPE layout from nxdk. Accessors identify this type by address. */
static const struct {
    uintptr_t procedures[6];
    uint32_t tag;
} event_type = {.tag = 0x746e7645}; /* Evnt */

enum sync_type { SYNC_EVENT, SYNC_MUTANT };

static struct sync_object {
    uint32_t handle, references;
    enum sync_type type;
    bool abandoned;
    union {
        struct dispatcher_event event;
        struct kapi_mutex mutant;
    };
} objects[32];
static uint32_t generation;
static uint32_t wait_flags[SCHED_TASK_COUNT];

static struct sync_object *find_object(uint32_t handle)
{
    struct sync_object *object = &objects[handle & 31];
    return handle && object->handle == handle ? object : NULL;
}

static uint32_t create_object(uint32_t *handle, const struct object_attributes *attr,
                              enum sync_type type, bool automatic, bool initial)
{
    if (!handle) {
        return STATUS_INVALID_PARAMETER;
    }
    if (attr && (attr->root || attr->name)) {
        return STATUS_NOT_SUPPORTED;
    }
    uint32_t flags = cpu_irq_save();
    uint32_t result = STATUS_INSUFFICIENT_RESOURCES;
    for (unsigned i = 0; i < sizeof(objects) / sizeof(objects[0]); i++) {
        struct sync_object *object = &objects[i];
        if (object->handle || object->references) {
            continue;
        }
        *object = (struct sync_object){
            .handle = SYNC_HANDLE | ((++generation & 0x7ffffu) << 5) | i,
            .type = type,
        };
        if (type == SYNC_EVENT) {
            initialize_event(&object->event, automatic, initial);
        } else if (initial) {
            kapi_mutex_lock(&object->mutant, 0);
        }
        *handle = object->handle;
        result = 0;
        break;
    }
    cpu_irq_restore(flags);
    return result;
}

static uint32_t STDCALL create_event(uint32_t *handle,
                                     const struct object_attributes *attr,
                                     uint32_t type, uint8_t initial)
{
    return type > 1 ? STATUS_INVALID_PARAMETER :
           create_object(handle, attr, SYNC_EVENT, type == 1, initial != 0);
}

static uint32_t STDCALL create_mutant(uint32_t *handle,
                                      const struct object_attributes *attr,
                                      uint8_t initial)
{
    return create_object(handle, attr, SYNC_MUTANT, false, initial != 0);
}

static uint32_t STDCALL set_event(uint32_t handle, int32_t *previous)
{
    uint32_t flags = cpu_irq_save(), result = STATUS_INVALID_HANDLE;
    struct sync_object *object = find_object(handle);
    if (object && object->type == SYNC_EVENT) {
        if (previous) {
            *previous = object->event.signal;
        }
        unsigned woken = sched_wake(&object->event,
                                    object->event.type ? 1 : UINT32_MAX);
        object->event.signal = !object->event.type || !woken;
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
        object->event.signal = 0;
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
        if (kapi_mutex_unlock(&object->mutant)) {
            if (previous) {
                *previous = before;
            }
            result = 0;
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
        object->handle = 0;
        *status = 0;
    }
    cpu_irq_restore(flags);
    return true;
}

bool xbox_sync_event_valid(uint32_t handle)
{
    uint32_t flags = cpu_irq_save();
    struct sync_object *object = find_object(handle);
    bool valid = object && object->type == SYNC_EVENT;
    cpu_irq_restore(flags);
    return valid;
}

uint32_t xbox_sync_signal_handle(uint32_t handle)
{
    return set_event(handle, NULL);
}

static uint32_t wait_event_locked(struct dispatcher_event *event, uint32_t timeout,
                                  bool alertable)
{
    if (alertable && xbox_apc_pending()) {
        return XBOX_STATUS_USER_APC;
    }
    if (event->signal) {
        if (event->type) {
            event->signal = 0;
        }
        return 0;
    }
    int result = xbox_apc_block(event, timeout, alertable);
    return result == SCHED_INTERRUPTED ? XBOX_STATUS_USER_APC :
           result == SCHED_TIMED_OUT ? STATUS_TIMEOUT : 0;
}

static uint32_t wait_mutant_locked(struct sync_object *object, uint32_t timeout,
                                   bool alertable)
{
    uint32_t start = timer_ticks();
    for (;;) {
        if (alertable && xbox_apc_pending()) {
            return XBOX_STATUS_USER_APC;
        }
        if (kapi_mutex_lock(&object->mutant, 0)) {
            uint32_t result = object->abandoned ? STATUS_ABANDONED : 0;
            object->abandoned = false;
            return result;
        }
        uint32_t elapsed = timer_ticks() - start;
        if (timeout != SCHED_FOREVER && elapsed >= timeout) {
            return STATUS_TIMEOUT;
        }
        uint32_t remaining = timeout == SCHED_FOREVER ? timeout : timeout - elapsed;
        int result = xbox_apc_block(&object->mutant, remaining, alertable);
        if (result == SCHED_INTERRUPTED) {
            return XBOX_STATUS_USER_APC;
        }
    }
}

bool xbox_sync_wait(uint32_t handle, uint32_t timeout, bool alertable, uint32_t *status)
{
    if ((handle & 0xff000000u) != SYNC_HANDLE) {
        return false;
    }
    uint32_t flags = cpu_irq_save();
    struct sync_object *object = find_object(handle);
    *status = STATUS_INVALID_HANDLE;
    if (object) {
        object->references++;
        *status = object->type == SYNC_EVENT ?
                  wait_event_locked(&object->event, timeout, alertable) :
                  wait_mutant_locked(object, timeout, alertable);
        object->references--;
    }
    cpu_irq_restore(flags);
    return true;
}

static uint32_t STDCALL reference_by_handle(uint32_t handle, const void *type, void **out)
{
    if (!out) {
        return STATUS_INVALID_PARAMETER;
    }
    *out = NULL;
    uint32_t flags = cpu_irq_save();
    struct sync_object *object = find_object(handle);
    uint32_t status = STATUS_INVALID_HANDLE;
    if (object) {
        status = 0xc0000024u; /* STATUS_OBJECT_TYPE_MISMATCH */
        if (object->type == SYNC_EVENT && (!type || type == &event_type)) {
            object->references++;
            *out = &object->event;
            status = 0;
        }
    }
    cpu_irq_restore(flags);
    return status;
}

static void __attribute__((fastcall)) dereference(void *address)
{
    uint32_t flags = cpu_irq_save();
    for (unsigned i = 0; i < sizeof(objects) / sizeof(objects[0]); i++) {
        if (&objects[i].event == address && objects[i].type == SYNC_EVENT &&
            objects[i].references) {
            objects[i].references--;
            break;
        }
    }
    cpu_irq_restore(flags);
}

static int32_t STDCALL signal_event(struct dispatcher_event *event,
                                    int32_t increment, uint8_t wait)
{
    (void)increment; /* CopperMine currently uses round-robin priority. */
    uint32_t flags = cpu_irq_save();
    if (!is_event(event)) {
        cpu_irq_restore(flags);
        return 0;
    }
    int32_t previous = event->signal;
    unsigned woken = sched_wake(event, event->type ? 1 : UINT32_MAX);
    event->signal = !event->type || !woken;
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

static uint32_t STDCALL wait_dispatcher_event(struct dispatcher_event *event,
                                               uint32_t reason, int8_t mode,
                                               uint8_t alertable,
                                               const int64_t *time)
{
    (void)reason;
    uint32_t flags = cpu_irq_save(), result = STATUS_NOT_SUPPORTED;
    unsigned task = sched_current_id();
    if (wait_flags[task]) {
        flags = wait_flags[task];
        wait_flags[task] = 0;
    }
    if (event && !is_event(event)) {
        /* Timers, semaphores and mutants: xbox-ke.c. */
        cpu_irq_restore(flags);
        return xbox_ke_wait(event, time);
    }
    if (is_event(event) && task && mode >= 0 && mode <= 1 &&
        (!time || (*time <= 0 && *time >= -(int64_t)UINT32_MAX))) {
        uint32_t units = time ? (uint32_t)-*time : 0;
        uint32_t ms = time ? units / 10000 + (units % 10000 != 0) :
                             SCHED_FOREVER;
        result = wait_event_locked(event, ms, alertable);
    }
    cpu_irq_restore(flags);
    if (result == XBOX_STATUS_USER_APC) {
        xbox_apc_deliver();
    }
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
    for (unsigned i = 0; i < sizeof(objects) / sizeof(objects[0]); i++) {
        struct sync_object *object = &objects[i];
        if ((object->handle || object->references) && object->type == SYNC_MUTANT &&
            object->mutant.owner == owner) {
            object->mutant = (struct kapi_mutex){0};
            object->abandoned = true;
            sched_wake(&object->mutant, 1);
        }
    }
    cpu_irq_restore(flags);
}

void xbox_sync_finish(void)
{
    for (unsigned i = 0; i < sizeof(objects) / sizeof(objects[0]); i++) {
        objects[i].handle = 0;
        objects[i].references = 0;
    }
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

static void STDCALL enter_critical(struct critical_section *section)
{
    uint32_t flags = cpu_irq_save();
    uintptr_t thread = thread_token();
    section->locks++;
    while (section->owner && section->owner != thread) {
        sched_block(section, SCHED_FOREVER);
    }
    section->owner = thread;
    section->recursion++;
    section->signal = 0;
    cpu_irq_restore(flags);
}

static void STDCALL leave_critical(struct critical_section *section)
{
    uint32_t flags = cpu_irq_save();
    if (section->owner == thread_token() && section->recursion > 0) {
        section->locks--;
        if (--section->recursion == 0) {
            section->owner = 0;
            section->signal = 1;
            sched_wake(section, 1);
        }
    }
    cpu_irq_restore(flags);
}

uint32_t xbox_sync_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 16: return (uintptr_t)&event_type;
    case 108: return (uintptr_t)initialize_event;
    case 145: return (uintptr_t)signal_event;
    case 159: return (uintptr_t)wait_dispatcher_event;
    case 186: return (uintptr_t)clear_event;
    case 189: return (uintptr_t)create_event;
    case 192: return (uintptr_t)create_mutant;
    case 221: return (uintptr_t)release_mutant;
    case 225: return (uintptr_t)set_event;
    case 246: return (uintptr_t)reference_by_handle;
    case 250: return (uintptr_t)dereference;
    case 277: return (uintptr_t)enter_critical;
    case 291: return (uintptr_t)initialize_critical;
    case 294: return (uintptr_t)leave_critical;
    default: return 0;
    }
}
