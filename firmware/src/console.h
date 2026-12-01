/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_CONSOLE_H
#define FW_CONSOLE_H

#include <stdarg.h>

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);

/* Send everything printed so far to another output (e.g. the screen). */
void console_replay(void (*out)(char c));

/* Minimal printf: supports %s %c %d %u %x %X and %%, with optional
 * zero-padding and width for numbers (e.g. %08x). */
void kprintf(const char *fmt, ...);
void kvprintf(const char *fmt, va_list ap);

/* Restore the firmware's header and text console after a title exits. */
void boot_screen_restore(void);
void boot_screen_status(const char *message);

#endif
