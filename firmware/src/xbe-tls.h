/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBE_TLS_H
#define FW_XBE_TLS_H

#include "xbe.h"

/* Xbox KPCR and its embedded processor control block. The remaining PRCB
 * storage is reserved (Cxbx-Reloaded, core/kernel/common/types.h). */
struct title_prcb {
    struct title_thread *current_thread, *next_thread, *idle_thread;
    uint32_t reserved_0c[7];
    struct {
        void *next, *prev;
    } dpc_list;
    uint32_t dpc_active;
    uint8_t reserved_34[0x224];
};

struct title_pcr {
    uint32_t exception_list;
    void *stack_base, *stack_limit;
    uint32_t subsystem_tib, fiber_data, arbitrary_user;
    struct title_pcr *tib_self, *self;
    struct title_prcb *prcb;
    uint8_t irql, reserved_25[3];
    struct title_prcb prcb_data;
};

/* The title sees this ETHREAD both through FS:[0x28] and through a
 * referenced thread handle. Offsets and sizes follow nxdk's xboxkrnl.h. */
struct title_thread {
    uint8_t type, absolute, size, inserted;
    int32_t signal;
    uintptr_t wait_next, wait_prev, mutant_next, mutant_prev;
    uint32_t kernel_time;
    void *stack_base, *stack_limit, *kernel_stack, *tls;
    uint8_t state, alerted[2], alertable, npx_state;
    int8_t saturation, priority;
    uint8_t reserved_33[0x44 - 0x33];
    void *process;
    uint8_t reserved_48[0x70 - 0x48];
    int8_t base_priority;
    uint8_t reserved_71[4], suspend_count, preempted, terminated;
    uint8_t reserved_78[0x110 - 0x78];
    uint64_t create_time, exit_time;
    uint32_t exit_status, reaper_list[2], id, start_address;
    uint8_t reserved_134[0x140 - 0x134];
};

struct xbe_tls {
    /* OBJECT_HEADER immediately precedes its aligned Body. */
    struct {
        int32_t pointers, handles;
        void *type;
        uint32_t flags;
    } object_header;
    _Alignas(8) struct title_thread object;
    void *allocation;
    uint32_t pages;
    uint32_t selector;
    void *stack_top;            /* initial stack pointer, below the TLS vector */
};

enum xbe_result xbe_tls_prepare(struct xbe_tls *thread, uint32_t base,
                               uint32_t image_size, uint32_t directory,
                               void *stack, void *top, unsigned slot, uint32_t minimum);
void xbe_tls_release(struct xbe_tls *thread);
struct title_pcr *xbe_tls_pcr(uint16_t selector);

#endif
