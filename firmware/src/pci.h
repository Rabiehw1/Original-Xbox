/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_PCI_H
#define FW_PCI_H

#include <stdint.h>

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg);
void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg,
                 uint32_t val);

/* Print every function found on buses 0..max_bus. Returns the count. */
int pci_scan(uint8_t max_bus);

#endif
