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
 */
#include <stdint.h>

#include "console.h"
#include "cpu.h"
#include "gpu.h"
#include "idt.h"
#include "pci.h"
#include "pic.h"
#include "timer.h"

#define FW_NAME    "Original-Xbox firmware"
#define FW_VERSION "0.2.0"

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

    kprintf("\n");
    step("Hardware bring-up finished. Idling.");

    for (;;) {
        cpu_hlt();
    }
}
