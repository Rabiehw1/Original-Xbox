/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Coppermine firmware: boot sequence.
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
 * Before any of this, the pre-RAM stage (src/mem/preram.asm) has brought
 * up and checked RAM using only ROM and registers, and passes the
 * qualified size in MiB.
 *
 * Milestone 3: video.
 *   8. board            (SMBus: system controller, AV cable, encoder)
 *   9. display          (640x480x32 framebuffer, boot screen, text console)
 *
 * Milestone 4: kernel core.
 *  10. memory           (paging and physical page allocation)
 *  11. tasks            (preemptive scheduler, blocking waits, mutexes,
 *                        semaphores, events, heap; native title smoke test
 *                        and kernel self-tests)
 *
 * Milestone 5: storage demo.
 *  12. storage          (ATAPI disc, XDVDFS, retail XBE launch)
 */
#include <stdint.h>

#include "console.h"
#include "cpu.h"
#include "fb.h"
#include "font.h"
#include "gpu.h"
#include "idt.h"
#include "mm.h"
#include "kernel-image.h"
#include "pci.h"
#include "pic.h"
#include "sched.h"
#include "storage.h"
#include "timer.h"
#include "video.h"

#define FW_NAME    "Coppermine firmware"
#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif

#ifdef MEM_ALLOW_RAM_PROBE
/* Find how much RAM responds, in MiB, by writing a distinct marker at the
 * start of each MiB and reading them all back. The firmware's writable
 * region lies between MiB boundaries. Testing skips the low title area. */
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
#endif

/* Spec section 5: after PCI enumeration and GPU setup, confirm the memory
 * controller still works. Non-destructive: saves each word, writes a
 * marker at every power-of-two address from 1 MiB up (all before reading
 * any back), checks them, then restores the originals. Below 1 MiB is
 * skipped because it is reserved for boot scratch and title memory. */
static int mem_recheck(uint32_t mib)
{
    enum { MAX_POINTS = 8 };
    volatile uint32_t *addr[MAX_POINTS];
    uint32_t saved[MAX_POINTS];
    int n = 0;

    for (uint32_t a = 1u << 20; a < (mib << 20) && n < MAX_POINTS; a <<= 1) {
        addr[n] = (volatile uint32_t *)a;
        saved[n] = *addr[n];
        n++;
    }
    for (int i = 0; i < n; i++) {
        *addr[i] = (uint32_t)addr[i] ^ 0x5AA5C33Cu;
    }
    int bad = -1;
    for (int i = 0; i < n; i++) {
        if (*addr[i] != ((uint32_t)addr[i] ^ 0x5AA5C33Cu)) {
            bad = i;
            break;
        }
    }
    for (int i = 0; i < n; i++) {
        *addr[i] = saved[i];
    }
    if (bad >= 0) {
        kprintf("  memory check FAILED at %08x\n", (uint32_t)addr[bad]);
        return -1;
    }
    kprintf("  memory still good after PCI/GPU setup (%d addresses)\n", n);
    return 0;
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

void boot_screen_restore(void)
{
    if (MEMPROFILE_EMULATOR) {
        /* A nonblack scanout signals a picture to Power On. Clear stale
         * pixels on title teardown, but never overwrite active scanout. */
        if (g_fb.pixels && !fb_title_active()) {
            fb_fill_rect(0, 0, g_fb.width, g_fb.height, 0);
            fb_flush();
        }
        return;
    }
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

void boot_screen_status(const char *message)
{
    if (!MEMPROFILE_EMULATOR || !g_fb.pixels || fb_title_active()) {
        return;
    }
    /* One line per '\n'-separated part of the message, up to four. */
    enum { MAX_LINES = 4, LINE_STEP = FONT_HEIGHT + 4 };
    unsigned lines = 1;
    for (const char *p = message; *p && lines < MAX_LINES; p++) {
        lines += *p == '\n';
    }
    fb_fill_rect(0, 0, g_fb.width, g_fb.height, RGB(0x0C, 0x15, 0x18));
    uint32_t left = g_fb.width / 8;
    uint32_t width = g_fb.width - 2 * left;
    uint32_t top = g_fb.height / 3;
    fb_fill_rect(left, top, width, 78 + (lines - 1) * LINE_STEP,
                 RGB(0x18, 0x29, 0x2B));
    fb_fill_rect(left, top, width, 2, RGB(0xE9, 0x98, 0x69));
    fb_draw_string(left + 16, top + 16, FW_NAME " " FW_VERSION,
                   RGB(0xF7, 0xED, 0xDE), RGB(0x18, 0x29, 0x2B));
    const char *p = message;
    for (unsigned line = 0; line < lines; line++) {
        char text[64];
        unsigned n = 0;
        while (*p && *p != '\n') {
            if (n + 1 < sizeof(text)) {
                text[n++] = *p;
            }
            p++;
        }
        text[n] = 0;
        if (*p == '\n') {
            p++;
        }
        fb_draw_string(left + 16, top + 43 + line * LINE_STEP, text,
                       RGB(0xAE, 0xCB, 0xBE), RGB(0x18, 0x29, 0x2B));
    }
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

static void display_uptime(void *arg)
{
    (void)arg;
    for (;;) {
        sched_preempt_disable();
        if (!fb_title_active()) {
            draw_uptime(timer_ticks() / TIMER_HZ);
        }
        sched_preempt_enable();
        sched_sleep(TIMER_HZ);
    }
}

static _Noreturn void boot_failure(const char *message)
{
    boot_screen_status(message);
    kprintf("  ERROR: %s. Halting.\n", message);
    kprintf("[fw-status] failed: %s\n", message);
    cpu_cli();
    for (;;) {
        cpu_hlt();
    }
}

void fw_main(uint32_t qualified_mib)
{
    console_init();
    kprintf("\n%s %s\n\n", FW_NAME, FW_VERSION);

    step("RAM");
    kprintf("  memory profile %s: %u MiB qualified before RAM use\n",
            MEMPROFILE_ID, qualified_mib);
    uint32_t ram_mib = qualified_mib;
#ifdef MEM_ALLOW_RAM_PROBE
    /* Emulator profiles only: the emulator can also be set to 128 MiB. */
    uint32_t probed = probe_ram_mib(128);
    if (probed > ram_mib) {
        kprintf("  emulator probe: %u MiB responding, using that\n", probed);
        ram_mib = probed;
    }
#endif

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
        boot_failure("no timer interrupts arriving");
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
    if (mem_recheck(ram_mib) != 0) {
        boot_failure("RAM failed its post-PCI check");
    }

    step("Board");
    video_detect_outputs();

    step("Display");
    /* Framebuffer at the bottom of the top VIDEO_FRAMEBUFFER_RESERVE_BYTES of RAM. Later stages must treat this
     * range as reserved. */
    if ((ram_mib << 20) <= VIDEO_FRAMEBUFFER_RESERVE_BYTES + (1u << 20)) {
        boot_failure("insufficient RAM for the kernel and framebuffer");
    }
    uint32_t fb_phys = (ram_mib << 20) - VIDEO_FRAMEBUFFER_RESERVE_BYTES;
    if (video_init(fb_phys) == 0) {
        kprintf("  %ux%u, 32 bpp, framebuffer at %08x\n", g_fb.width,
                g_fb.height, fb_phys);
        /* video_init already cleared the emulator framebuffer. */
        if (!MEMPROFILE_EMULATOR) {
            boot_screen_restore();
        }
    } else {
        kprintf("  no display (GPU not available)\n");
    }

    step("Kernel memory");
    if (mm_init(ram_mib << 20, VIDEO_FRAMEBUFFER_RESERVE_BYTES) != 0) {
        boot_failure("memory manager initialization failed");
    }
    kprintf("  paging enabled, %u free pages\n", mm_free_page_count());
    kprintf("  kernel PE at %08x, %u bytes\n", KERNEL_IMAGE_BASE, kernel_image.size);

    step("Kernel scheduler");
    if (!MEMPROFILE_EMULATOR && g_fb.pixels && sched_create(display_uptime, 0) != 0) {
        boot_failure("could not start the uptime task");
    }
    if (!storage_start()) {
        boot_failure("could not start the disc loader");
    }
    kprintf("[fw-status] ok: hardware and kernel started\n");
    sched_run();
}
