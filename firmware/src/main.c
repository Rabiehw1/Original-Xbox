/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Original-Xbox firmware: boot sequence.
 *
 * Milestone 2: bring up the core hardware.
 *   1. console          (serial + debug port)
 *   2. RAM size probe
 *   3. CPU              (FPU/SSE, MTRRs, caches)
 *   4. interrupts       (IDT, 8259 PICs) and a breakpoint self-test
 *   5. timers           (8254 PIT at 1 kHz, CPU clock measurement, RTC)
 *   6. PCI              (bus numbering, BAR assignment, bridge windows)
 *   7. GPU              (find NV2A, check its registers respond)
 *
 * Milestone 3: video.
 *   8. board            (SMBus: system controller, AV cable, encoder)
 *   9. display          (640x480x32 framebuffer, boot screen, text console)
 */
#include <stdint.h>

#include "console.h"
#include "cpu.h"
#include "fb.h"
#include "font.h"
#include "gpu.h"
#include "idt.h"
#include "pci.h"
#include "pic.h"
#include "timer.h"
#include "video.h"

#define FW_NAME    "Original-Xbox firmware"
#define FW_VERSION "0.3.0"

/* Find how much RAM responds, in MiB, by writing a distinct marker at the
 * start of each MiB and reading them all back. The first 1 MiB holds our
 * data and stack, so testing starts at 1 MiB. */
static uint32_t probe_ram_mib(uint32_t max_mib)
{
    volatile uint32_t *p;
    uint32_t mib;

    for (mib = 1; mib < max_mib; mib++) {
        p = (volatile uint32_t *)(mib << 20);
        *p = 0x5A000000u | mib;
    }
    for (mib = 1; mib < max_mib; mib++) {
        p = (volatile uint32_t *)(mib << 20);
        if (*p != (0x5A000000u | mib)) {
            break;
        }
    }
    return mib;
}

/* Round down to a power of two (MTRRs need power-of-two sizes). */
static uint32_t pow2_floor(uint32_t v)
{
    uint32_t p = 1;
    while (p <= v / 2) {
        p <<= 1;
    }
    return p;
}

static void step(const char *name)
{
    kprintf("[%5u ms] %s\n", timer_ticks(), name);
}

/* ---- boot screen --------------------------------------------------------- */

#define COLOR_BG      RGB(0x10, 0x12, 0x14)
#define COLOR_BAR     RGB(0x1E, 0x5C, 0x2E)
#define COLOR_TITLE   RGB(0xFF, 0xFF, 0xFF)
#define COLOR_SUB     RGB(0xB8, 0xE0, 0xC0)
#define COLOR_TEXT    RGB(0xD8, 0xDC, 0xE0)
#define HEADER_H      56
#define MARGIN        16

static void boot_screen(void)
{
    fb_fill_rect(0, 0, g_fb.width, g_fb.height, COLOR_BG);
    fb_fill_rect(0, 0, g_fb.width, HEADER_H, COLOR_BAR);
    fb_draw_string(MARGIN, 10, FW_NAME " " FW_VERSION, COLOR_TITLE,
                   COLOR_BAR);
    fb_draw_string(MARGIN, 30, "clean-room boot firmware", COLOR_SUB,
                   COLOR_BAR);

    /* Colour test strip: red, green, blue, white, then a grey ramp. */
    static const uint32_t swatches[] = {
        RGB(0xE0, 0x30, 0x30), RGB(0x30, 0xC0, 0x40), RGB(0x30, 0x60, 0xE0),
        RGB(0xFF, 0xFF, 0xFF),
    };
    uint32_t sw = 40, sy = HEADER_H + 8;
    for (uint32_t i = 0; i < 4; i++) {
        fb_fill_rect(MARGIN + i * sw, sy, sw, 8, swatches[i]);
    }
    for (uint32_t i = 0; i < 16; i++) {
        uint8_t v = (uint8_t)(i * 17);
        fb_fill_rect(MARGIN + 4 * sw + i * 10, sy, 10, 8, RGB(v, v, v));
    }

    /* Text console below; replay the log printed so far. */
    uint32_t top = sy + 16;
    fbcon_enable(MARGIN, top, g_fb.width - 2 * MARGIN,
                 g_fb.height - top - MARGIN, COLOR_TEXT, COLOR_BG);
    console_replay(fbcon_putc);
    fb_flush();
}

static void draw_uptime(uint32_t secs)
{
    if (!g_fb.pixels) {
        return;
    }
    char buf[] = "uptime 00:00:00";
    uint32_t h = secs / 3600, m = (secs / 60) % 60, s = secs % 60;
    buf[7] = (char)('0' + (h / 10) % 10);
    buf[8] = (char)('0' + h % 10);
    buf[10] = (char)('0' + m / 10);
    buf[11] = (char)('0' + m % 10);
    buf[13] = (char)('0' + s / 10);
    buf[14] = (char)('0' + s % 10);
    uint32_t x = g_fb.width - MARGIN - (sizeof(buf) - 1) * FONT_WIDTH;
    fb_draw_string(x, 20, buf, COLOR_SUB, COLOR_BAR);
    fb_flush();
}

void fw_main(void)
{
    console_init();
    kprintf("\n%s %s\n\n", FW_NAME, FW_VERSION);

    step("RAM");
    uint32_t ram_mib = probe_ram_mib(128);
    kprintf("  %u MiB responding\n", ram_mib);

    step("CPU");
    cpu_init(pow2_floor(ram_mib) << 20);
    kprintf("  %s family %u model %u stepping %u\n", g_cpu.vendor,
            g_cpu.family, g_cpu.model, g_cpu.stepping);
    kprintf("  FPU on, SSE %s, MTRRs %s, caches on\n",
            (g_cpu.has_sse && g_cpu.has_fxsr) ? "on" : "not available",
            g_cpu.has_mtrr ? "set (RAM write-back, flash write-protect)"
                           : "not available");

    step("Interrupts");
    idt_init();
    pic_init(IRQ_BASE_VECTOR);
    kprintf("  IDT loaded, PICs remapped to vectors %02x-%02x\n",
            IRQ_BASE_VECTOR, IRQ_BASE_VECTOR + 15);
    kprintf("  local APIC: %s\n", apic_virtual_wire()
                                      ? "virtual-wire mode"
                                      : "not in use, PIC wired to CPU");
    __asm__ volatile("int3");

    step("Timers");
    timer_init();
    cpu_sti();
    if (!timer_wait_first_tick()) {
        kprintf("  ERROR: no timer interrupts arriving. Halting.\n");
        for (;;) {
            cpu_cli();
            cpu_hlt();
        }
    }
    uint32_t t0 = timer_ticks();
    sleep_ms(250);
    kprintf("  PIT at %u Hz: slept 250 ms, counted %u ticks\n", TIMER_HZ,
            timer_ticks() - t0);
    uint32_t mhz = timer_measure_cpu_mhz();
    if (mhz) {
        kprintf("  CPU clock about %u MHz\n", mhz);
    }
    struct rtc_time rt;
    rtc_read(&rt);
    kprintf("  RTC %u-%02u-%02u %02u:%02u:%02u\n", rt.year, rt.month, rt.day,
            rt.hour, rt.minute, rt.second);

    step("PCI");
    pci_enumerate();

    step("GPU");
    gpu_init();

    step("Board");
    video_detect_outputs();

    step("Display");
    /* Framebuffer in the top 4 MiB of RAM. Later stages must treat this
     * range as reserved. */
    uint32_t fb_phys = (ram_mib - 4) << 20;
    if (video_init(fb_phys) == 0) {
        kprintf("  %ux%u, 32 bpp, framebuffer at %08x\n", g_fb.width,
                g_fb.height, fb_phys);
        boot_screen();
    } else {
        kprintf("  no display (GPU not available)\n");
    }

    kprintf("\n");
    step("Bring-up finished. Idling.");

    uint32_t last = (uint32_t)-1;
    for (;;) {
        uint32_t secs = timer_ticks() / 1000;
        if (secs != last) {
            last = secs;
            draw_uptime(secs);
        }
        cpu_hlt();
    }
}
