/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * PCI enumeration and resource assignment.
 *
 * Written from:
 *   - PCI Local Bus Specification 2.x: configuration mechanism #1
 *     (0xCF8/0xCFC), type 0 header, BAR sizing procedure, command register,
 *     class codes.
 *   - PCI-to-PCI Bridge Architecture Specification 1.1: type 1 header, bus
 *     number registers, I/O and memory window registers.
 *
 * The allocator is a simple bump allocator. Each bridge gets the range its
 * children used, aligned to the bridge window granularity (4 KiB for I/O,
 * 1 MiB for memory). Prefetchable BARs are placed in the ordinary memory
 * window, which the bridge spec allows; the prefetchable window is
 * disabled.
 */
#include <stdint.h>

#include <stdbool.h>

#include "console.h"
#include "io.h"
#include "cpu.h"
#include "pci.h"

#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC

/* Address ranges handed out to devices. The memory window sits below the
 * flash (0xFF000000) and clear of the CPU's local APIC area at 0xFEE00000.
 * The I/O window avoids legacy ISA ports. */
#define PCI_MEM_START 0xE0000000u
#define PCI_MEM_END   0xFE000000u
#define PCI_IO_START  0xC000u
#define PCI_IO_END    0xF000u

static uint32_t pci_address(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
    return 0x80000000u | ((uint32_t)bus << 16) |
           ((uint32_t)(dev & 0x1F) << 11) | ((uint32_t)(fn & 0x07) << 8) |
           (reg & 0xFC);
}

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
    uint32_t flags = cpu_irq_save();
    outl(PCI_CONFIG_ADDRESS, pci_address(bus, dev, fn, reg));
    uint32_t value = inl(PCI_CONFIG_DATA);
    cpu_irq_restore(flags);
    return value;
}

void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg,
                 uint32_t val)
{
    uint32_t flags = cpu_irq_save();
    outl(PCI_CONFIG_ADDRESS, pci_address(bus, dev, fn, reg));
    outl(PCI_CONFIG_DATA, val);
    cpu_irq_restore(flags);
}

uint16_t pci_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
    uint32_t v = pci_read32(bus, dev, fn, reg & 0xFC);
    return (reg & 2) ? (v >> 16) : (v & 0xFFFF);
}

void pci_write16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg,
                 uint16_t val)
{
    uint32_t flags = cpu_irq_save();
    outl(PCI_CONFIG_ADDRESS, pci_address(bus, dev, fn, reg));
    outw(PCI_CONFIG_DATA + (reg & 2), val);
    cpu_irq_restore(flags);
}

void pci_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg,
                uint8_t value)
{
    uint32_t flags = cpu_irq_save();
    outl(PCI_CONFIG_ADDRESS, pci_address(bus, dev, fn, reg));
    outb(PCI_CONFIG_DATA + (reg & 3), value);
    cpu_irq_restore(flags);
}

/* Base class names from the PCI Code and ID Assignment Specification. */
static const char *class_name(uint8_t base)
{
    switch (base) {
    case 0x01: return "storage";
    case 0x02: return "network";
    case 0x03: return "display";
    case 0x04: return "multimedia";
    case 0x05: return "memory";
    case 0x06: return "bridge";
    case 0x0C: return "serial bus";
    default:   return "other";
    }
}

static uint32_t align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1) & ~(a - 1);
}

struct alloc {
    uint32_t mem;
    uint32_t io;
    uint32_t fixed_lo, fixed_hi;   /* fixed memory BARs placed on this bus */
};

/* The console's fixed BAR addresses (xboxdevwiki.net/PCI, from a console's
 * configuration dump). Titles link their own GPU, audio, USB and network
 * drivers and reach these devices at these addresses, so a BAR listed here
 * is placed here rather than by the allocator. */
static const struct {
    uint8_t bus, dev, fn, bar;
    uint32_t base;
} fixed_bars[] = {
    {0, 2, 0, 0, 0xFED00000u},  /* OHCI USB 0 */
    {0, 3, 0, 0, 0xFED08000u},  /* OHCI USB 1 */
    {0, 4, 0, 0, 0xFEF00000u},  /* NIC registers */
    {0, 4, 0, 1, 0x0000E000u},  /* NIC I/O */
    {0, 5, 0, 0, 0xFE800000u},  /* APU */
    {0, 6, 0, 0, 0x0000D000u},  /* AC97 I/O */
    {0, 6, 0, 1, 0x0000D200u},  /* AC97 I/O */
    {0, 6, 0, 2, 0xFEC00000u},  /* AC97 registers */
    {0, 9, 0, 4, 0x0000FF60u},  /* IDE bus master */
    {1, 0, 0, 0, 0xFD000000u},  /* NV2A registers */
    {1, 0, 0, 1, 0xF0000000u},  /* NV2A framebuffer aperture */
};

/* The fixed base for a BAR, if it's listed and fits the BAR's size. */
static bool fixed_base(uint8_t bus, uint8_t dev, uint8_t fn, int bar,
                       uint32_t size, uint32_t *base)
{
    for (unsigned i = 0; i < sizeof(fixed_bars) / sizeof(fixed_bars[0]); i++) {
        if (fixed_bars[i].bus == bus && fixed_bars[i].dev == dev &&
            fixed_bars[i].fn == fn && fixed_bars[i].bar == bar &&
            (fixed_bars[i].base & (size - 1)) == 0) {
            *base = fixed_bars[i].base;
            return true;
        }
    }
    return false;
}

static uint8_t next_bus;

static int function_present(uint8_t bus, uint8_t dev, uint8_t fn)
{
    uint16_t vendor = pci_read16(bus, dev, fn, PCI_VENDOR_ID);
    return vendor != 0xFFFF && vendor != 0x0000;
}

static int is_multifunction(uint8_t bus, uint8_t dev)
{
    return (pci_read32(bus, dev, 0, PCI_HEADER_TYPE) >> 16) & 0x80;
}

static uint8_t header_type(uint8_t bus, uint8_t dev, uint8_t fn)
{
    return (pci_read32(bus, dev, fn, PCI_HEADER_TYPE) >> 16) & 0x7F;
}

/* Size and assign BARs 0..nbars-1 of one function. */
static void assign_bars(uint8_t bus, uint8_t dev, uint8_t fn, int nbars,
                        struct alloc *a, uint16_t *cmd_bits)
{
    for (int i = 0; i < nbars; i++) {
        uint8_t reg = PCI_BAR0 + 4 * i;
        uint32_t orig = pci_read32(bus, dev, fn, reg);

        pci_write32(bus, dev, fn, reg, 0xFFFFFFFF);
        uint32_t probe = pci_read32(bus, dev, fn, reg);
        pci_write32(bus, dev, fn, reg, orig);

        if (probe == 0 || probe == 0xFFFFFFFF) {
            continue; /* BAR not implemented */
        }

        if (probe & 1) {
            /* I/O BAR */
            uint32_t size = ~(probe & 0xFFFFFFFC) + 1;
            size &= 0xFFFF;
            if (size == 0) {
                continue;
            }
            uint32_t base;
            if (fixed_base(bus, dev, fn, i, size, &base)) {
                pci_write32(bus, dev, fn, reg, base);
                *cmd_bits |= PCI_CMD_IO;
                kprintf("    BAR%d  io   %04x-%04x fixed\n", i, base,
                        base + size - 1);
                continue;
            }
            base = align_up(a->io, size);
            if (base + size > PCI_IO_END) {
                kprintf("    BAR%d: out of I/O space (%u bytes)\n", i, size);
                continue;
            }
            pci_write32(bus, dev, fn, reg, base);
            a->io = base + size;
            *cmd_bits |= PCI_CMD_IO;
            kprintf("    BAR%d  io   %04x-%04x\n", i, base, base + size - 1);
        } else {
            /* Memory BAR */
            int is64 = ((probe >> 1) & 3) == 2;
            int pref = (probe >> 3) & 1;
            uint32_t size = ~(probe & 0xFFFFFFF0) + 1;
            uint32_t base = align_up(a->mem, size);

            if (size && fixed_base(bus, dev, fn, i, size, &base)) {
                pci_write32(bus, dev, fn, reg, base);
                *cmd_bits |= PCI_CMD_MEMORY;
                if (!a->fixed_hi || base < a->fixed_lo) {
                    a->fixed_lo = base;
                }
                if (base + size - 1 > a->fixed_hi) {
                    a->fixed_hi = base + size - 1;
                }
                kprintf("    BAR%d  mem  %08x-%08x%s fixed\n", i, base,
                        base + size - 1, pref ? " prefetch" : "");
            } else if (size == 0 || base < a->mem || base + size > PCI_MEM_END) {
                kprintf("    BAR%d: out of memory space (%u bytes)\n", i,
                        size);
            } else {
                pci_write32(bus, dev, fn, reg, base);
                a->mem = base + size;
                *cmd_bits |= PCI_CMD_MEMORY;
                kprintf("    BAR%d  mem  %08x-%08x%s\n", i, base,
                        base + size - 1, pref ? " prefetch" : "");
            }
            if (is64) {
                /* Place it below 4 GiB and skip the upper half. */
                pci_write32(bus, dev, fn, reg + 4, 0);
                i++;
            }
        }
    }
}

static void scan_bus(uint8_t bus, struct alloc *a);

static void setup_bridge(uint8_t bus, uint8_t dev, uint8_t fn,
                         struct alloc *a)
{
    uint8_t secondary = ++next_bus;

    /* Temporarily claim every bus number below us so config cycles reach
     * any further bridges while we scan. */
    uint32_t nums = pci_read32(bus, dev, fn, PCI_BUS_NUMBERS);
    nums = (nums & 0xFF000000) | (0xFFu << 16) | ((uint32_t)secondary << 8) |
           bus;
    pci_write32(bus, dev, fn, PCI_BUS_NUMBERS, nums);

    a->mem = align_up(a->mem, 1u << 20);
    a->io = align_up(a->io, 1u << 12);
    uint32_t mem_start = a->mem, io_start = a->io;
    uint32_t outer_lo = a->fixed_lo, outer_hi = a->fixed_hi;
    a->fixed_lo = a->fixed_hi = 0;

    kprintf("  bridge %02x:%02x.%u -> bus %u\n", bus, dev, fn, secondary);
    scan_bus(secondary, a);

    a->mem = align_up(a->mem, 1u << 20);
    a->io = align_up(a->io, 1u << 12);

    /* Final subordinate bus number. */
    nums = (nums & 0xFF00FFFF) | ((uint32_t)next_bus << 16);
    pci_write32(bus, dev, fn, PCI_BUS_NUMBERS, nums);

    /* Memory window (1 MiB granularity); base > limit disables it. It
     * covers the allocated range and any fixed BARs behind the bridge. */
    uint32_t win_lo = mem_start, win_hi = a->mem - 1;
    bool any = a->mem > mem_start;
    if (a->fixed_hi) {
        win_lo = any && mem_start < a->fixed_lo ? mem_start : a->fixed_lo;
        win_hi = any && a->mem - 1 > a->fixed_hi ? a->mem - 1 : a->fixed_hi;
        any = true;
    }
    if (any) {
        pci_write32(bus, dev, fn, PCI_MEM_BASE_LIMIT,
                    (win_hi & 0xFFF00000) | ((win_lo & 0xFFF00000) >> 16));
        /* The bridge's own range counts as fixed for the bus above. */
        if (a->fixed_hi) {
            if (!outer_hi || a->fixed_lo < outer_lo) {
                outer_lo = a->fixed_lo;
            }
            if (a->fixed_hi > outer_hi) {
                outer_hi = a->fixed_hi;
            }
        }
    } else {
        pci_write32(bus, dev, fn, PCI_MEM_BASE_LIMIT, 0x0000FFF0);
    }
    a->fixed_lo = outer_lo;
    a->fixed_hi = outer_hi;

    /* I/O window (4 KiB granularity, 16-bit addressing). */
    uint32_t io_reg = pci_read32(bus, dev, fn, PCI_IO_BASE_LIMIT) & 0xFFFF0000;
    if (a->io > io_start) {
        io_reg |= (((a->io - 1) >> 8) & 0xF0) << 8 | ((io_start >> 8) & 0xF0);
    } else {
        io_reg |= 0x00F0; /* base 0xF000 > limit 0x0FFF */
    }
    pci_write32(bus, dev, fn, PCI_IO_BASE_LIMIT, io_reg);
    pci_write32(bus, dev, fn, PCI_IO_UPPER, 0);

    /* Prefetchable window disabled. */
    pci_write32(bus, dev, fn, PCI_PREF_BASE_LIMIT, 0x0000FFF0);
    pci_write32(bus, dev, fn, PCI_PREF_BASE_UPPER, 0);
    pci_write32(bus, dev, fn, PCI_PREF_LIMIT_UPPER, 0);

    kprintf("  bridge %02x:%02x.%u window mem %08x-%08x\n", bus, dev, fn,
            any ? win_lo & 0xFFF00000 : mem_start, any ? win_hi | 0xFFFFF : mem_start);

    uint16_t cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
    pci_write16(bus, dev, fn, PCI_COMMAND,
                cmd | PCI_CMD_IO | PCI_CMD_MEMORY | PCI_CMD_MASTER);
}

static void setup_function(uint8_t bus, uint8_t dev, uint8_t fn,
                           struct alloc *a)
{
    uint32_t id = pci_read32(bus, dev, fn, PCI_VENDOR_ID);
    uint32_t class_rev = pci_read32(bus, dev, fn, PCI_CLASS_REV);
    uint8_t base = class_rev >> 24;
    uint8_t sub = (class_rev >> 16) & 0xFF;
    uint8_t htype = header_type(bus, dev, fn);

    kprintf("  %02x:%02x.%u  %04x:%04x  class %02x%02x (%s)\n", bus, dev, fn,
            id & 0xFFFF, id >> 16, base, sub, class_name(base));

    /* Turn decoding off while BARs are sized and moved. */
    uint16_t cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
    pci_write16(bus, dev, fn, PCI_COMMAND,
                cmd & ~(PCI_CMD_IO | PCI_CMD_MEMORY));

    uint16_t enable = 0;
    if (htype == 0) {
        assign_bars(bus, dev, fn, 6, a, &enable);
        if (enable) {
            enable |= PCI_CMD_MASTER;
        }
        pci_write16(bus, dev, fn, PCI_COMMAND, cmd | enable);
    } else if (htype == 1) {
        assign_bars(bus, dev, fn, 2, a, &enable);
        setup_bridge(bus, dev, fn, a);
    }
}

static void scan_bus(uint8_t bus, struct alloc *a)
{
    for (uint8_t dev = 0; dev < 32; dev++) {
        if (!function_present(bus, dev, 0)) {
            continue;
        }
        int nfn = is_multifunction(bus, dev) ? 8 : 1;
        for (uint8_t fn = 0; fn < nfn; fn++) {
            if (function_present(bus, dev, fn)) {
                setup_function(bus, dev, fn, a);
            }
        }
    }
}

void pci_enumerate(void)
{
    struct alloc a = { PCI_MEM_START, PCI_IO_START, 0, 0 };
    next_bus = 0;
    scan_bus(0, &a);
}

int pci_find(uint16_t vendor, uint16_t device, uint8_t *out_bus,
             uint8_t *out_dev, uint8_t *out_fn)
{
    for (unsigned bus = 0; bus <= next_bus; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            for (uint8_t fn = 0; fn < 8; fn++) {
                uint32_t id = pci_read32(bus, dev, fn, PCI_VENDOR_ID);
                if ((id & 0xFFFF) == vendor && (id >> 16) == device) {
                    *out_bus = bus;
                    *out_dev = dev;
                    *out_fn = fn;
                    return 0;
                }
            }
        }
    }
    return -1;
}

uint32_t pci_bar_address(uint8_t bus, uint8_t dev, uint8_t fn, int bar)
{
    return pci_read32(bus, dev, fn, PCI_BAR0 + 4 * bar) & 0xFFFFFFF0;
}
