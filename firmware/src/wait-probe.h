/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_WAIT_PROBE_H
#define FW_WAIT_PROBE_H

#include <stdbool.h>
#include <stdint.h>

struct isr_frame;

/* Wait probe (see wait-probe.c): find the data a spinning title thread
 * reads, then watch who writes it. */
void wait_probe_title_reset(void);
/* A non-executable XBE section, a candidate for hiding. */
void wait_probe_add_data(uint32_t address, uint32_t size);
/* From the activity report: task is spinning at eip. regs: eax, ebx,
 * ecx, edx, esi, edi, ebp, esp. Only the first request is taken. */
void wait_probe_request(unsigned task, uint32_t eip, uint32_t esp,
                        const uint32_t regs[8]);
/* Timer IRQ, interrupts off. */
void wait_probe_tick(struct isr_frame *f);
/* #DB and #PF; true if handled. */
bool wait_probe_exception(struct isr_frame *f);
/* Activity report, task context. */
void wait_probe_report(void);
/* True once after the probe has results nobody printed yet. */
bool wait_probe_has_news(void);

#endif
