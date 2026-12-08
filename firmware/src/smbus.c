/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * SMBus host controller in the MCPX (PCI 10de:01b4).
 *
 * The controller follows the AMD-756 SMBus register layout: global status,
 * global enable (protocol + start), host address, host data and host
 * command. Written from:
 *   - AMD-756 Peripheral Bus Controller Data Sheet (SMBus registers),
 *   - System Management Bus Specification 2.0 (byte-data protocol),
 *   - the emulated controller in hw/xbox/amd_smbus.c and xbox_pci.c
 *     (BAR1 holds the registers) and the device addresses wired up in
 *     hw/xbox/xbox.c.
 */
#include <stdint.h>

#include "console.h"
#include "io.h"
#include "pci.h"
#include "smbus.h"

#define MCPX_SMBUS_VENDOR 0x10DE
#define MCPX_SMBUS_DEVICE 0x01B4
#define SMBUS_BAR 1

#define SMB_GLOBAL_STATUS  0x00
#define SMB_GLOBAL_ENABLE  0x02
#define SMB_HOST_ADDRESS   0x04
#define SMB_HOST_DATA      0x06
#define SMB_HOST_COMMAND   0x08

#define GS_ABRT_STS  (1 << 0)
#define GS_COL_STS   (1 << 1)
#define GS_PRERR_STS (1 << 2)
#define GS_HST_STS   (1 << 3)
#define GS_HCYC_STS  (1 << 4)
#define GS_TO_STS    (1 << 5)
#define GS_CLEAR     0x3F
#define GS_ERRORS    (GS_ABRT_STS | GS_COL_STS | GS_PRERR_STS | GS_TO_STS)

#define GE_BYTE_DATA 0x02
#define GE_HOST_STC  (1 << 3)

static uint16_t smb_io;

int smbus_init(void)
{
    uint8_t bus, dev, fn;
    if (pci_find(MCPX_SMBUS_VENDOR, MCPX_SMBUS_DEVICE, &bus, &dev, &fn)) {
        return -1;
    }
    uint32_t bar = pci_read32(bus, dev, fn, PCI_BAR0 + 4 * SMBUS_BAR);
    if (!(bar & 1) || (bar & 0xFFFC) == 0) {
        return -1;
    }
    smb_io = bar & 0xFFFC;
    return 0;
}

static int smbus_transfer(uint8_t addr, uint8_t cmd, int read, uint8_t *data)
{
    if (!smb_io) {
        return -1;
    }

    outb(smb_io + SMB_GLOBAL_STATUS, GS_CLEAR);
    outb(smb_io + SMB_HOST_ADDRESS, (uint8_t)((addr << 1) | (read ? 1 : 0)));
    outb(smb_io + SMB_HOST_COMMAND, cmd);
    if (!read) {
        outb(smb_io + SMB_HOST_DATA, *data);
    }
    outb(smb_io + SMB_GLOBAL_ENABLE, GE_BYTE_DATA | GE_HOST_STC);

    for (int i = 0; i < 100000; i++) {
        uint8_t st = inb(smb_io + SMB_GLOBAL_STATUS);
        if (st & GS_ERRORS) {
            outb(smb_io + SMB_GLOBAL_STATUS, GS_CLEAR);
            return -1;
        }
        if ((st & GS_HCYC_STS) && !(st & GS_HST_STS)) {
            if (read) {
                *data = inb(smb_io + SMB_HOST_DATA);
            }
            outb(smb_io + SMB_GLOBAL_STATUS, GS_CLEAR);
            return 0;
        }
    }
    return -1; /* timed out */
}

int smbus_read_byte(uint8_t addr, uint8_t cmd, uint8_t *val)
{
    return smbus_transfer(addr, cmd, 1, val);
}

int smbus_write_byte(uint8_t addr, uint8_t cmd, uint8_t val)
{
    return smbus_transfer(addr, cmd, 0, &val);
}
