/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_IDT_H
#define FW_IDT_H

#include <stdint.h>

#define IRQ_BASE_VECTOR 0x20

/* Stack layout built by isr.asm (lowest address first). */
struct isr_frame {
    uint32_t gs, fs, es, ds;
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;
    uint32_t vector, error_code;
    uint32_t eip, cs, eflags;
};

typedef void (*irq_handler_t)(struct isr_frame *frame);

void idt_init(void);
void irq_set_handler(unsigned irq, irq_handler_t handler);

#endif
