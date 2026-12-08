/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_PIC_H
#define FW_PIC_H

#include <stdint.h>

void pic_init(uint8_t base_vector);
void pic_unmask(unsigned irq);
void pic_mask(unsigned irq);
void pic_eoi(unsigned irq);
int pic_is_spurious(unsigned irq);

#endif
