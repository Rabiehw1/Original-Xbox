/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_CONSOLE_H
#define FW_CONSOLE_H

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);

/* Minimal printf: supports %s %c %d %u %x %X and %%, with optional
 * zero-padding and width for numbers (e.g. %08x). */
void kprintf(const char *fmt, ...);

#endif
