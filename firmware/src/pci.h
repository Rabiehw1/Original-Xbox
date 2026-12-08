/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_PCI_H
#define FW_PCI_H

#include <stdint.h>

#define PCI_VENDOR_ID     0x00
#define PCI_COMMAND       0x04
#define PCI_CLASS_REV     0x08
#define PCI_HEADER_TYPE   0x0C
#define PCI_BAR0          0x10
#define PCI_BUS_NUMBERS   0x18  /* bridge: primary, secondary, subordinate */
#define PCI_IO_BASE_LIMIT 0x1C  /* bridge */
#define PCI_MEM_BASE_LIMIT 0x20 /* bridge */
#define PCI_PREF_BASE_LIMIT 0x24 /* bridge */
#define PCI_PREF_BASE_UPPER 0x28 /* bridge */
#define PCI_PREF_LIMIT_UPPER 0x2C /* bridge */
#define PCI_IO_UPPER      0x30  /* bridge */

#define PCI_CMD_IO     0x0001
#define PCI_CMD_MEMORY 0x0002
#define PCI_CMD_MASTER 0x0004

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg);
void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg,
                 uint32_t val);
uint16_t pci_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg);
void pci_write16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg,
                 uint16_t val);

void pci_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t value);

/* Number the buses behind bridges, size and assign every BAR, program
 * bridge windows and enable decoding. Prints what it does. */
void pci_enumerate(void);

/* Find a function by vendor/device ID after pci_enumerate(). Returns 0 and
 * fills bus/dev/fn on success, -1 if not present. */
int pci_find(uint16_t vendor, uint16_t device, uint8_t *bus, uint8_t *dev,
             uint8_t *fn);

/* Assigned address of a memory BAR (flag bits stripped). */
uint32_t pci_bar_address(uint8_t bus, uint8_t dev, uint8_t fn, int bar);

#endif
