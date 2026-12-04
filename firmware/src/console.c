/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Debug console.
 *
 * Output goes to two places:
 *   - COM1 (0x3F8) on the SMSC LPC47M157 Super I/O chip found on debug
 *     kits. The chip is configured through its index/data ports at 0x2E,
 *     following SMSC's public LPC47M15x datasheet (config key 0x55 to enter,
 *     0xAA to exit; logical device 4 is serial port 1).
 *   - Port 0xE9, the de-facto emulator debug port (QEMU's isa-debugcon).
 *
 * On a retail console neither device exists and the writes are ignored.
 * The UART is programmed as a standard 16550 (National Semiconductor
 * PC16550D datasheet).
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include "console.h"
#include "sched.h"
#include "fb.h"
#include "io.h"

#define SUPERIO_PORT        0x2E
#define SUPERIO_ENTER       0x55
#define SUPERIO_EXIT        0xAA
#define SUPERIO_REG_LDN     0x07
#define SUPERIO_REG_ACTIVE  0x30
#define SUPERIO_REG_BASE_HI 0x60
#define SUPERIO_REG_BASE_LO 0x61
#define SUPERIO_REG_IRQ     0x70
#define SUPERIO_LDN_COM1    0x04

#define COM1        0x3F8
#define UART_THR    0   /* transmit holding (DLAB=0) */
#define UART_DLL    0   /* divisor low (DLAB=1) */
#define UART_IER    1
#define UART_DLM    1   /* divisor high (DLAB=1) */
#define UART_FCR    2
#define UART_LCR    3
#define UART_MCR    4
#define UART_LSR    5
#define UART_SCR    7
#define UART_LSR_THRE 0x20

#define DEBUGCON_PORT 0xE9

static void superio_write(uint8_t reg, uint8_t val)
{
    outb(SUPERIO_PORT, reg);
    outb(SUPERIO_PORT + 1, val);
}

static void superio_enable_com1(void)
{
    outb(SUPERIO_PORT, SUPERIO_ENTER);
    superio_write(SUPERIO_REG_LDN, SUPERIO_LDN_COM1);
    superio_write(SUPERIO_REG_BASE_HI, COM1 >> 8);
    superio_write(SUPERIO_REG_BASE_LO, COM1 & 0xFF);
    superio_write(SUPERIO_REG_IRQ, 4);
    superio_write(SUPERIO_REG_ACTIVE, 1);
    outb(SUPERIO_PORT, SUPERIO_EXIT);
}

static void uart_init(void)
{
    outb(COM1 + UART_IER, 0x00);    /* no interrupts */
    outb(COM1 + UART_LCR, 0x80);    /* DLAB on */
    outb(COM1 + UART_DLL, 0x01);    /* 115200 baud */
    outb(COM1 + UART_DLM, 0x00);
    outb(COM1 + UART_LCR, 0x03);    /* 8N1, DLAB off */
    outb(COM1 + UART_FCR, 0xC7);    /* FIFO on, cleared */
    outb(COM1 + UART_MCR, 0x03);    /* DTR + RTS */
}

/* Unassigned LPC I/O reads as all ones. Leave serial enabled on an
 * unidentified device unless its 16550 scratch register also fails. */
static bool uart_present = true;

void console_init(void)
{
    superio_enable_com1();
    uart_init();
    uart_present = inb(COM1 + UART_LSR) != 0xff;
    if (!uart_present) {
        uint8_t scratch = inb(COM1 + UART_SCR);
        outb(COM1 + UART_SCR, 0x55);
        uart_present = inb(COM1 + UART_SCR) == 0x55;
        outb(COM1 + UART_SCR, scratch);
    }
}

/* Everything printed is also kept here so it can be replayed onto the
 * screen once video is up. */
#define LOG_SIZE 8192
static char log_buf[LOG_SIZE];
static uint32_t log_len;

void console_replay(void (*out)(char c))
{
    for (uint32_t i = 0; i < log_len; i++) {
        out(log_buf[i]);
    }
}

void console_putc(char c)
{
    if (c != '\r') {
        if (log_len < LOG_SIZE) {
            log_buf[log_len++] = c;
        }
        fbcon_putc(c);
    }
    if (uart_present) {
        if (c == '\n') {
            console_putc('\r');
        }
        /* Bounded wait so a missing UART can't hang the boot. */
        for (int i = 0; i < 100000; i++) {
            if (inb(COM1 + UART_LSR) & UART_LSR_THRE) {
                break;
            }
        }
        outb(COM1 + UART_THR, (uint8_t)c);
    }

    if (c != '\r') {
        outb(DEBUGCON_PORT, (uint8_t)c);
    }
}

/* When E9 is the only remaining sink, x86 string output can dispatch a
 * run of bytes in one hypervisor exit. Keep boot display, replay buffer,
 * and UART on the normal byte path while any of them accepts output. */
static const char *console_text(const char *s, char delimiter)
{
    while (*s && *s != delimiter) {
        if (uart_present || log_len < LOG_SIZE || !fb_title_active() ||
            *s == '\r') {
            console_putc(*s++);
            continue;
        }
        const char *part = s;
        uint32_t count = 0;
        do {
            s++;
            count++;
        } while (count < 128 && *s && *s != delimiter && *s != '\r');
        __asm__ volatile("rep outsb" : "+S"(part), "+c"(count)
                         : "d"((uint16_t)DEBUGCON_PORT) : "memory");
    }
    return s;
}

void console_puts(const char *s)
{
    sched_preempt_disable();
    console_text(s, '\0');
    sched_preempt_enable();
}

static void put_unsigned(uint32_t v, unsigned base, int upper, int width,
                         char pad)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[11];
    int n = 0;

    do {
        buf[n++] = digits[v % base];
        v /= base;
    } while (v);

    while (width > n) {
        console_putc(pad);
        width--;
    }
    while (n) {
        console_putc(buf[--n]);
    }
}

void kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
}

void kvprintf(const char *fmt, va_list ap)
{
    /* One message at a time: no task switch mid-message, so lines from
     * different tasks never interleave. Interrupts stay on, so slow serial
     * output can't make the timer miss ticks. */
    sched_preempt_disable();

    while (*fmt) {
        if (*fmt != '%') {
            fmt = console_text(fmt, '%');
            continue;
        }
        fmt++;

        char pad = ' ';
        int width = 0;
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt++ - '0');
        }
        /* DbgPrint callers write %ld and %lx; long is 32 bits here. */
        while (*fmt == 'l') {
            fmt++;
        }

        char specifier = *fmt++;
        switch (specifier) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            console_puts(s ? s : "(null)");
            break;
        }
        case 'c':
            console_putc((char)va_arg(ap, int));
            break;
        case 'd': {
            int v = va_arg(ap, int);
            if (v < 0) {
                console_putc('-');
                v = -v;
                width = width ? width - 1 : 0;
            }
            put_unsigned((uint32_t)v, 10, 0, width, pad);
            break;
        }
        case 'u':
            put_unsigned(va_arg(ap, uint32_t), 10, 0, width, pad);
            break;
        case 'x':
            put_unsigned(va_arg(ap, uint32_t), 16, 0, width, pad);
            break;
        case 'p':   /* DbgPrint pointers: 32-bit, zero-padded hex */
            put_unsigned(va_arg(ap, uint32_t), 16, 0, 8, '0');
            break;
        case 'X':
            put_unsigned(va_arg(ap, uint32_t), 16, 1, width, pad);
            break;
        case '%':
            console_putc('%');
            break;
        case '\0':
            fmt--;
            break;
        default:
            console_putc('%');
            console_putc(specifier);
            break;
        }
    }

    sched_preempt_enable();
}
