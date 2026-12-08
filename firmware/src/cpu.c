/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * CPU bring-up: identification, FPU/SSE enable, MTRRs and caches.
 *
 * Written from the Intel SDM:
 *   Vol. 2  CPUID (leaf 0 vendor string, leaf 1 feature flags)
 *   Vol. 3  "Memory Cache Control" (CR0.CD/NW, MTRRs, MTRR programming
 *           sequence), "System Programming for Instruction Set Extensions"
 *           (CR0.EM/MP/NE, CR4.OSFXSR/OSXMMEXCPT).
 */
#include <stdint.h>

#include "console.h"
#include "cpu.h"

struct cpu_info g_cpu;

static void cpu_identify(void)
{
    uint32_t a, b, c, d;

    cpuid(0, &a, &b, &c, &d);
    *(uint32_t *)&g_cpu.vendor[0] = b;
    *(uint32_t *)&g_cpu.vendor[4] = d;
    *(uint32_t *)&g_cpu.vendor[8] = c;
    g_cpu.vendor[12] = '\0';

    cpuid(1, &a, &b, &c, &d);
    g_cpu.stepping = a & 0xF;
    g_cpu.model = (a >> 4) & 0xF;
    g_cpu.family = (a >> 8) & 0xF;
    g_cpu.has_tsc = (d >> 4) & 1;
    g_cpu.has_msr = (d >> 5) & 1;
    g_cpu.has_apic = (d >> 9) & 1;
    g_cpu.has_mtrr = (d >> 12) & 1;
    g_cpu.has_fxsr = (d >> 24) & 1;
    g_cpu.has_sse = (d >> 25) & 1;
}

static void fpu_init(void)
{
    uint32_t cr0 = read_cr0();
    cr0 &= ~(CR0_EM | CR0_TS);
    cr0 |= CR0_MP | CR0_NE;
    write_cr0(cr0);
    __asm__ volatile("fninit");

    if (g_cpu.has_fxsr && g_cpu.has_sse) {
        write_cr4(read_cr4() | CR4_OSFXSR | CR4_OSXMMEXCPT);
    }
}

/* Mask for a variable-range MTRR covering size bytes (a power of two).
 * The P6 family has 36 physical address bits. */
static uint64_t mtrr_mask(uint32_t size)
{
    const uint64_t phys_mask = (1ull << 36) - 1;
    return (~((uint64_t)size - 1) & phys_mask) | (1u << 11); /* valid */
}

static void mtrr_init(uint32_t ram_bytes)
{
    if (!g_cpu.has_msr || !g_cpu.has_mtrr) {
        return;
    }

    uint32_t vcnt = rdmsr(MSR_MTRRCAP) & 0xFF;

    /* SDM sequence: disable caching, flush, disable MTRRs, program, re-enable. */
    write_cr0(read_cr0() | CR0_CD);
    wbinvd();
    wrmsr(MSR_MTRR_DEF_TYPE, MTRR_TYPE_UC); /* E=0: MTRRs off */

    for (uint32_t i = 0; i < vcnt; i++) {
        wrmsr(MSR_MTRR_PHYSMASK(i), 0);
    }

    /* RAM: write-back. Everything else defaults to uncached. */
    if (vcnt > 0) {
        wrmsr(MSR_MTRR_PHYSBASE(0), 0x00000000 | MTRR_TYPE_WB);
        wrmsr(MSR_MTRR_PHYSMASK(0), mtrr_mask(ram_bytes));
    }
    /* Flash (top 16 MiB, holds our code): write-protect, so reads cache. */
    if (vcnt > 1) {
        wrmsr(MSR_MTRR_PHYSBASE(1), 0xFF000000u | MTRR_TYPE_WP);
        wrmsr(MSR_MTRR_PHYSMASK(1), mtrr_mask(16u << 20));
    }

    wrmsr(MSR_MTRR_DEF_TYPE, (1u << 11) | MTRR_TYPE_UC); /* E=1 */
    wbinvd();
}

/* Local APIC register offsets and LVT delivery modes (Intel SDM Vol. 3,
 * "Advanced Programmable Interrupt Controller"). Virtual-wire mode is
 * described in the Intel MultiProcessor Specification 1.4, section 3.6.2. */
#define APIC_BASE_ENABLE (1u << 11)
#define APIC_REG_SVR     0x0F0
#define APIC_REG_LINT0   0x350
#define APIC_REG_LINT1   0x360
#define APIC_SVR_ENABLE  (1u << 8)
#define APIC_DM_NMI      (4u << 8)
#define APIC_DM_EXTINT   (7u << 8)

int apic_virtual_wire(void)
{
    if (!g_cpu.has_apic || !g_cpu.has_msr) {
        return 0;
    }

    uint64_t base_msr = rdmsr(MSR_APIC_BASE);
    if (!(base_msr & APIC_BASE_ENABLE)) {
        return 0; /* APIC globally disabled: PIC drives INTR directly */
    }

    uint32_t base = (uint32_t)base_msr & 0xFFFFF000u;
    volatile uint32_t *svr = (volatile uint32_t *)(base + APIC_REG_SVR);
    volatile uint32_t *lint0 = (volatile uint32_t *)(base + APIC_REG_LINT0);
    volatile uint32_t *lint1 = (volatile uint32_t *)(base + APIC_REG_LINT1);

    *svr = APIC_SVR_ENABLE | 0xFF;  /* enabled, spurious vector 0xFF */
    *lint0 = APIC_DM_EXTINT;        /* 8259 INTR passes straight through */
    *lint1 = APIC_DM_NMI;
    return 1;
}

void cpu_init(uint32_t ram_bytes)
{
    cpu_identify();
    fpu_init();
    mtrr_init(ram_bytes);

    /* Enable caching: clear CD and NW. */
    write_cr0(read_cr0() & ~(CR0_CD | CR0_NW));
    wbinvd();
}
