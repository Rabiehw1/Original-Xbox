/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "console.h"
#include "cpu.h"
#include "xbox-io-trace.h"
#include "xbox-kernel.h"

enum { TRACE_CAPACITY = 10 };

struct io_trace_entry {
    const char *operation;
    uint32_t caller, handle, argument, status, information;
};

static struct io_trace_entry entries[TRACE_CAPACITY];
static unsigned next, count;

void xbox_io_trace_reset(void)
{
    uint32_t flags = cpu_irq_save();
    next = count = 0;
    cpu_irq_restore(flags);
}

void xbox_io_trace_record(const char *operation, uint32_t caller,
                          uint32_t handle, uint32_t argument,
                          uint32_t status, uint32_t information)
{
    if (!xbox_in_title_image(caller)) {
        return;
    }
    uint32_t flags = cpu_irq_save();
    entries[next] = (struct io_trace_entry){
        operation, caller, handle, argument, status, information,
    };
    next = (next + 1) % TRACE_CAPACITY;
    if (count < TRACE_CAPACITY) {
        count++;
    }
    cpu_irq_restore(flags);
}

void xbox_io_trace_dump(void)
{
    struct io_trace_entry snapshot[TRACE_CAPACITY];
    uint32_t flags = cpu_irq_save();
    unsigned used = count;
    unsigned oldest = (next + TRACE_CAPACITY - used) % TRACE_CAPACITY;
    for (unsigned i = 0; i < used; i++) {
        snapshot[i] = entries[(oldest + i) % TRACE_CAPACITY];
    }
    cpu_irq_restore(flags);

    kprintf("  [kernel] recent title I/O (%u of %u, oldest first)\n",
            used, TRACE_CAPACITY);
    for (unsigned i = 0; i < used; i++) {
        const struct io_trace_entry *entry = &snapshot[i];
        kprintf("  [kernel] I/O %s caller=%08x handle=%08x arg=%08x "
                "status=%08x information=%08x\n",
                entry->operation, entry->caller, entry->handle,
                entry->argument, entry->status, entry->information);
    }
}
