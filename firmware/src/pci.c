/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * PCI configuration access using configuration mechanism #1 (ports
 * 0xCF8/0xCFC), as defined in the PCI Local Bus Specification 2.x.
 */
#include <stdint.h>

#include "console.h"
#include "io.h"
#include "pci.h"

#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA    0xCFC

static uint32_t pci_address(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)(dev & 0x1F) << 11) |
           ((uint32_t)(fn & 0x07) << 8) | (reg & 0xFC);
}

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
    outl(PCI_CONFIG_ADDRESS, pci_address(bus, dev, fn, reg));
    return inl(PCI_CONFIG_DATA);
}

void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg,
                 uint32_t val)
{
    outl(PCI_CONFIG_ADDRESS, pci_address(bus, dev, fn, reg));
    outl(PCI_CONFIG_DATA, val);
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

int pci_scan(uint8_t max_bus)
{
    int found = 0;

    for (unsigned bus = 0; bus <= max_bus; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            for (uint8_t fn = 0; fn < 8; fn++) {
                uint32_t id = pci_read32(bus, dev, fn, 0x00);
                if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0x0000) {
                    if (fn == 0) {
                        break;
                    }
                    continue;
                }

                uint32_t class_rev = pci_read32(bus, dev, fn, 0x08);
                uint8_t base = class_rev >> 24;
                uint8_t sub = (class_rev >> 16) & 0xFF;

                kprintf("  %02x:%02x.%u  %04x:%04x  class %02x%02x (%s)\n",
                        bus, dev, fn, id & 0xFFFF, id >> 16, base, sub,
                        class_name(base));
                found++;

                if (fn == 0) {
                    uint32_t hdr = pci_read32(bus, dev, fn, 0x0C);
                    if (!(hdr & 0x00800000)) {
                        break; /* single-function device */
                    }
                }
            }
        }
    }

    return found;
}
