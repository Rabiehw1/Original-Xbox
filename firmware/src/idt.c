/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Interrupt descriptor table and dispatch.
 *
 * Gate format and exception list from the Intel SDM Vol. 3, "Interrupt and
 * Exception Handling". Hardware IRQs arrive via the 8259 PICs (pic.c).
 */
#include <stdint.h>

#include "console.h"
#include "cpu.h"
#include "idt.h"
#include "xbox-calltrace.h"
#include "mm.h"
#include "wait-probe.h"
#include "pic.h"
#include "sched.h"
#include "xbox-kernel.h"

struct idt_gate {
    uint16_t offset_lo;
    uint16_t selector;
    uint8_t zero;
    uint8_t type_attr;
    uint16_t offset_hi;
} __attribute__((packed));

struct idt_ptr {
    uint16_t limit;
    uint32_t base;
} __attribute__((packed));

#define CODE_SEL 0x08
#define GATE_INT32 0x8E /* present, ring 0, 32-bit interrupt gate */

extern const uint32_t isr_stub_table[49];

static struct idt_gate idt[256];
static irq_handler_t irq_handlers[16];

static const char *const exception_names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow",
    "BOUND range exceeded", "invalid opcode", "device not available",
    "double fault", "coprocessor segment overrun", "invalid TSS",
    "segment not present", "stack-segment fault", "general protection",
    "page fault", "reserved", "x87 FPU error", "alignment check",
    "machine check", "SIMD floating-point", "virtualization",
    "control protection", "reserved", "reserved", "reserved", "reserved",
    "reserved", "reserved", "reserved", "reserved", "security", "reserved",
};

static void idt_set_gate(unsigned vec, uint32_t handler)
{
    idt[vec].offset_lo = handler & 0xFFFF;
    idt[vec].selector = CODE_SEL;
    idt[vec].zero = 0;
    idt[vec].type_attr = GATE_INT32;
    idt[vec].offset_hi = handler >> 16;
}

void idt_init(void)
{
    for (unsigned v = 0; v < 32; v++) {
        idt_set_gate(v, isr_stub_table[v]);
    }
    for (unsigned i = 0; i < 16; i++) {
        idt_set_gate(IRQ_BASE_VECTOR + i, isr_stub_table[32 + i]);
    }
    idt_set_gate(SCHED_VECTOR, isr_stub_table[48]);

    struct idt_ptr p = { sizeof(idt) - 1, (uint32_t)idt };
    __asm__ volatile("lidt %0" : : "m"(p));
}

void irq_set_handler(unsigned irq, irq_handler_t handler)
{
    if (irq < 16) {
        irq_handlers[irq] = handler;
    }
}

static void exception(struct isr_frame *f)
{
    /* Breakpoints are used as a self-test and are not fatal. */
    if (f->vector == 3) {
        kprintf("  #BP breakpoint at %08x handled, resuming\n", f->eip);
        return;
    }
    /* The wait probe's single steps, watchpoints and hidden pages. */
    if (wait_probe_exception(f)) {
        return;
    }
    if (f->vector == 14 && !(f->error_code & 1) && mm_resolve_zero(read_cr2())) {
        return;
    }
    /* A fault in title code goes to the title's exception handlers. */
    if (xbox_seh_fault(f)) {
        return;
    }

    kprintf("\n*** CPU exception %u: %s\n", f->vector,
            exception_names[f->vector]);
    kprintf("    error=%08x eip=%08x cs=%04x eflags=%08x\n", f->error_code,
            f->eip, f->cs, f->eflags);
    kprintf("    eax=%08x ebx=%08x ecx=%08x edx=%08x\n", f->eax, f->ebx,
            f->ecx, f->edx);
    kprintf("    esi=%08x edi=%08x ebp=%08x\n", f->esi, f->edi, f->ebp);
    if (f->vector == 14) {
        kprintf("    cr2=%08x\n", read_cr2());
    }
    {
        /* Same privilege level: the stack continues above the frame. */
        const uint32_t *stack = (const uint32_t *)((uint32_t)&f->eflags + 4);
        if (mm_ram_range_present((uint32_t)stack, 16 * 4)) {
            for (int row = 0; row < 16; row += 4) {
                kprintf("    stack+%02x: %08x %08x %08x %08x\n", row * 4,
                        stack[row], stack[row + 1], stack[row + 2], stack[row + 3]);
            }
        }
    }
    xbox_trace_dump(96);
    kprintf("System halted.\n");
    kprintf("[fw-status] crashed: CPU exception %u (%s) at %08x\n", f->vector,
            exception_names[f->vector], f->eip);
    for (;;) {
        cpu_cli();
        cpu_hlt();
    }
}

struct isr_frame *isr_dispatch(struct isr_frame *f)
{
    if (f->vector < 32) {
        exception(f);
        return f;
    }
    if (f->vector == SCHED_VECTOR) {
        return sched_switch(f, true);
    }

    unsigned irq = f->vector - IRQ_BASE_VECTOR;
    if (irq >= 16 || pic_is_spurious(irq)) {
        return f;
    }
    if (irq_handlers[irq]) {
        irq_handlers[irq](f);
    }
    pic_eoi(irq);
    return irq == 0 ? sched_switch(f, false) : sched_irq_return(f);
}
