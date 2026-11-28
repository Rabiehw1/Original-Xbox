/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Cascaded 8259A interrupt controllers (master at 0x20, slave at 0xA0,
 * slave on master IRQ2), as on PC-compatible systems.
 *
 * Written from the Intel 8259A Programmable Interrupt Controller datasheet:
 * ICW1-ICW4 initialisation sequence, OCW1 (mask), OCW2 (EOI) and OCW3
 * (read in-service register).
 */
#include <stdint.h>

#include "io.h"
#include "pic.h"

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xA0
#define PIC2_DATA 0xA1

#define ICW1_INIT 0x10
#define ICW1_ICW4 0x01
#define ICW4_8086 0x01
#define OCW2_EOI  0x20
#define OCW3_READ_ISR 0x0B

static uint16_t irq_mask = 0xFFFF;

static void pic_write_mask(void)
{
    outb(PIC1_DATA, irq_mask & 0xFF);
    outb(PIC2_DATA, irq_mask >> 8);
}

void pic_init(uint8_t base_vector)
{
    outb(PIC1_CMD, ICW1_INIT | ICW1_ICW4);
    outb(PIC2_CMD, ICW1_INIT | ICW1_ICW4);
    outb(PIC1_DATA, base_vector);       /* ICW2: vector offset */
    outb(PIC2_DATA, base_vector + 8);
    outb(PIC1_DATA, 1 << 2);            /* ICW3: slave on IRQ2 */
    outb(PIC2_DATA, 2);                 /* ICW3: slave identity */
    outb(PIC1_DATA, ICW4_8086);
    outb(PIC2_DATA, ICW4_8086);

    irq_mask = 0xFFFF & ~(1u << 2);     /* everything masked but cascade */
    pic_write_mask();
}

void pic_unmask(unsigned irq)
{
    irq_mask &= ~(1u << irq);
    pic_write_mask();
}

void pic_mask(unsigned irq)
{
    irq_mask |= (1u << irq);
    pic_write_mask();
}

void pic_eoi(unsigned irq)
{
    if (irq >= 8) {
        outb(PIC2_CMD, OCW2_EOI);
    }
    outb(PIC1_CMD, OCW2_EOI);
}

/* IRQ7 and IRQ15 can fire spuriously; the in-service bit tells us. */
int pic_is_spurious(unsigned irq)
{
    if (irq == 7) {
        outb(PIC1_CMD, OCW3_READ_ISR);
        return !(inb(PIC1_CMD) & 0x80);
    }
    if (irq == 15) {
        outb(PIC2_CMD, OCW3_READ_ISR);
        if (!(inb(PIC2_CMD) & 0x80)) {
            outb(PIC1_CMD, OCW2_EOI);   /* master still saw IRQ2 */
            return 1;
        }
    }
    return 0;
}
