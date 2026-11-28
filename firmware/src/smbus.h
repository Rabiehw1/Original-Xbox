/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_SMBUS_H
#define FW_SMBUS_H

#include <stdint.h>

/* Known 7-bit device addresses on the console's SMBus. */
#define SMBUS_ADDR_SMC        0x10  /* system management controller */
#define SMBUS_ADDR_CONEXANT   0x45  /* CX25871 video encoder */
#define SMBUS_ADDR_TEMP       0x4C  /* ADM1032 temperature sensor */
#define SMBUS_ADDR_EEPROM     0x54  /* configuration EEPROM */
#define SMBUS_ADDR_FOCUS      0x6A  /* FS454 video encoder */
#define SMBUS_ADDR_XCALIBUR   0x70  /* Xcalibur video encoder */

/* Find the SMBus controller after PCI enumeration. Returns 0 on success. */
int smbus_init(void);

/* Byte-data transfers. Return 0 on success, -1 if the device didn't
 * answer or the controller reported an error. */
int smbus_read_byte(uint8_t addr, uint8_t cmd, uint8_t *val);
int smbus_write_byte(uint8_t addr, uint8_t cmd, uint8_t val);

#endif
