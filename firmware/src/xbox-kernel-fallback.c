/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Fallbacks for kernel exports the firmware does not implement yet.
 *
 * Every export in tools/xboxkrnl.exe.def has a generated fallback
 * (xbox-kernel-stubs.asm, xbox-kernel-table.c), so a title that imports
 * something missing still loads. A fallback function reports the first
 * call (and every power-of-two call after it) with the caller's address,
 * and returns STATUS_NOT_IMPLEMENTED for NTSTATUS exports or zero for the
 * rest. A data fallback is zeroed storage. The load log lists every
 * fallback a title imports, which is the to-do list for that title.
 */
#include <stddef.h>
#include "console.h"
#include "sched.h"
#include "xbox-kernel-table.h"

#define STATUS_NOT_IMPLEMENTED 0xC0000002u
#define MAX_ORDINAL 400

static uint32_t calls[MAX_ORDINAL];

const struct xbox_kernel_export_info *xbox_kernel_export_info(uint32_t ordinal)
{
    for (unsigned i = 0; i < xbox_kernel_export_count; i++) {
        if (xbox_kernel_exports[i].ordinal == ordinal) {
            return &xbox_kernel_exports[i];
        }
    }
    return NULL;
}

uint64_t xbox_kernel_fallback(uint32_t ordinal, uint32_t caller);

/* Called from the generated stubs (cdecl). The result goes to edx:eax. */
uint64_t xbox_kernel_fallback(uint32_t ordinal, uint32_t caller)
{
    const struct xbox_kernel_export_info *info = xbox_kernel_export_info(ordinal);
    const char *name = info ? info->name : "?";
    uint32_t n = ordinal < MAX_ORDINAL ? ++calls[ordinal] : 1;

    if (info && info->result == XBOX_KERNEL_NO_RETURN) {
        kprintf("  [kernel] not implemented: #%u %s from %08x; it does not "
                "return, so this thread stops here\n", ordinal, name, caller);
        for (;;) {
            sched_sleep(1000);
        }
    }

    uint64_t result = info && info->result == XBOX_KERNEL_RETURNS_NOT_IMPLEMENTED ?
                      STATUS_NOT_IMPLEMENTED : 0;
    if ((n & (n - 1)) == 0) {
        kprintf("  [kernel] not implemented: #%u %s from %08x -> %08x "
                "(call %u)\n", ordinal, name, caller, (uint32_t)result, n);
    }
    return result;
}
