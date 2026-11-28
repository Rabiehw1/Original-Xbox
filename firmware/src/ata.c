/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Read-only primary-master ATA PIO.
 * T13 ATA/ATAPI-6 (1410D rev. 3a) specifies the task file, PIO data-in,
 * IDENTIFY DEVICE, and READ SECTORS. ATA8-ACS defines IDENTIFY words
 * 106 and 117–118 for the logical sector size. The PCI IDE Controller
 * Specification defines the compatibility ports and native-mode BARs.
 * The Xbox IDE controller ID is documented in the public PCI ID database
 * and used by the emulated device in hw/ide/piix.c.
 */
#include <stdbool.h>

#include "ata.h"
#include "io.h"
#include "kapi.h"
#include "pci.h"
#include "timer.h"

#define NVIDIA_VENDOR 0x10DE
#define MCPX_IDE_DEVICE 0x01BC
#define INTEL_VENDOR 0x8086
#define PIIX3_IDE_DEVICE 0x7010
#define PIIX4_IDE_DEVICE 0x7111

#define PCI_CLASS_IDE 0x0101
#define PCI_IDE_PRIMARY_NATIVE 0x01
#define ATA_PRIMARY_COMMAND 0x1F0
#define ATA_PRIMARY_CONTROL 0x3F6

#define ATA_DATA 0
#define ATA_FEATURES 1
#define ATA_COUNT 2
#define ATA_LBA_LOW 3
#define ATA_LBA_MID 4
#define ATA_LBA_HIGH 5
#define ATA_DEVICE 6
#define ATA_COMMAND 7

#define ATA_SR_ERR 0x01
#define ATA_SR_DRQ 0x08
#define ATA_SR_DF 0x20
#define ATA_SR_DRDY 0x40
#define ATA_SR_BSY 0x80

#define ATA_CTL_NIEN 0x02
#define ATA_DEVICE_MASTER 0xA0
#define ATA_DEVICE_LBA 0x40
#define ATA_CMD_READ 0x20
#define ATA_CMD_IDENTIFY 0xEC

#define ATA_LBA28_SECTORS (1u << 28)
#define ATA_READ_MAX_SECTORS 256u
#define ATA_POLL_TIMEOUT_MS 5000u
#define ATA_POLL_LIMIT 8000000u

static uint16_t command_port;
static uint16_t control_port;
static uint32_t sectors;
/* One transfer at a time: other callers wait their turn (any task). */
static struct kapi_mutex channel_lock;

static enum ata_result configure_ports(void)
{
    uint8_t bus, dev, fn;
    if (pci_find(NVIDIA_VENDOR, MCPX_IDE_DEVICE, &bus, &dev, &fn) != 0 &&
        pci_find(INTEL_VENDOR, PIIX3_IDE_DEVICE, &bus, &dev, &fn) != 0 &&
        pci_find(INTEL_VENDOR, PIIX4_IDE_DEVICE, &bus, &dev, &fn) != 0) {
        return ATA_ABSENT;
    }

    uint32_t class_rev = pci_read32(bus, dev, fn, PCI_CLASS_REV);
    if ((class_rev >> 16) != PCI_CLASS_IDE) {
        return ATA_UNSUPPORTED;
    }

    uint32_t command = ATA_PRIMARY_COMMAND;
    uint32_t control = ATA_PRIMARY_CONTROL;
    if ((class_rev >> 8) & PCI_IDE_PRIMARY_NATIVE) {
        uint32_t bar0 = pci_read32(bus, dev, fn, PCI_BAR0);
        uint32_t bar1 = pci_read32(bus, dev, fn, PCI_BAR0 + 4);
        command = bar0 & ~3u;
        uint32_t control_base = bar1 & ~3u;
        if (!(bar0 & 1) || !(bar1 & 1) || !command || !control_base ||
            command > UINT16_MAX - ATA_COMMAND || control_base > UINT16_MAX - 2) {
            return ATA_UNSUPPORTED;
        }
        control = control_base + 2;
    }

    uint16_t pci_cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
    if (!(pci_cmd & PCI_CMD_IO)) {
        /* Use a dword with a zero status half, preserving W1C status bits. */
        pci_write32(bus, dev, fn, PCI_COMMAND, pci_cmd | PCI_CMD_IO);
        if (!(pci_read16(bus, dev, fn, PCI_COMMAND) & PCI_CMD_IO)) {
            return ATA_UNSUPPORTED;
        }
    }

    command_port = command;
    control_port = control;
    return ATA_OK;
}

static void settle(void)
{
    /* Alternate-status reads serialize the preceding task-file access
     * and provide the conventional ATA bus settling delay. */
    for (unsigned i = 0; i < 4; i++) {
        (void)inb(control_port);
    }
}

static enum ata_result wait_status(uint8_t set, uint8_t clear, bool check_error)
{
    uint32_t start = timer_ticks();
    /* The iteration limit also bounds the wait if the timer stops. */
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++) {
        uint8_t status = inb(control_port);
        if (status == 0xFF || status == 0) {
            return ATA_ABSENT;
        }
        if (!(status & ATA_SR_BSY)) {
            if (check_error && (status & (ATA_SR_ERR | ATA_SR_DF))) {
                return ATA_IO_ERROR;
            }
            if ((status & set) == set && !(status & clear)) {
                return ATA_OK;
            }
        }
        if (timer_ticks() - start >= ATA_POLL_TIMEOUT_MS) {
            break;
        }
    }
    return ATA_TIMEOUT;
}

static void read_sector(uint8_t *buffer)
{
    for (unsigned i = 0; i < ATA_SECTOR_SIZE; i += 2) {
        uint16_t data;
        __asm__ volatile("inw %1, %0"
                         : "=a"(data) : "Nd"((uint16_t)(command_port + ATA_DATA)));
        buffer[i] = data;
        buffer[i + 1] = data >> 8;
    }
    settle();
}

static enum ata_result identify_drive(void)
{
    outb(control_port, ATA_CTL_NIEN);
    outb(command_port + ATA_DEVICE, ATA_DEVICE_MASTER);
    settle();

    enum ata_result result = wait_status(0, ATA_SR_DRQ, false);
    if (result != ATA_OK) {
        return result;
    }

    outb(command_port + ATA_COUNT, 0);
    outb(command_port + ATA_LBA_LOW, 0);
    outb(command_port + ATA_LBA_MID, 0);
    outb(command_port + ATA_LBA_HIGH, 0);
    outb(command_port + ATA_COMMAND, ATA_CMD_IDENTIFY);
    settle();

    result = wait_status(ATA_SR_DRQ, 0, true);
    if (result == ATA_IO_ERROR) {
        uint8_t mid = inb(command_port + ATA_LBA_MID);
        uint8_t high = inb(command_port + ATA_LBA_HIGH);
        if ((mid == 0x14 && high == 0xEB) || (mid == 0x69 && high == 0x96)) {
            return ATA_UNSUPPORTED; /* packet device */
        }
        /* A present ATA disk never rejects IDENTIFY DEVICE; a rejection
         * with no packet signature means nothing is attached as master. */
        return ATA_ABSENT;
    }
    if (result != ATA_OK) {
        return result;
    }

    uint16_t identify[ATA_SECTOR_SIZE / 2];
    read_sector((uint8_t *)identify);
    result = wait_status(0, ATA_SR_DRQ, true);
    if (result != ATA_OK) {
        return result;
    }
    if (!(identify[49] & (1u << 9))) {
        return ATA_UNSUPPORTED; /* no LBA support */
    }
    if ((identify[106] & 0xD000) == 0x5000 &&
        (identify[117] != ATA_SECTOR_SIZE / 2 || identify[118] != 0)) {
        return ATA_UNSUPPORTED; /* larger logical sectors */
    }
    if ((identify[82] & (1u << 1)) && (identify[128] & 5) == 5) {
        return ATA_LOCKED;
    }

    uint32_t capacity = identify[60] | ((uint32_t)identify[61] << 16);
    if (!capacity) {
        return ATA_UNSUPPORTED;
    }
    __atomic_store_n(&sectors, capacity < ATA_LBA28_SECTORS ? capacity :
                                             ATA_LBA28_SECTORS, __ATOMIC_RELEASE);
    return ATA_OK;
}

enum ata_result ata_init(void)
{
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    __atomic_store_n(&sectors, 0, __ATOMIC_RELAXED);
    enum ata_result result = configure_ports();
    if (result == ATA_OK) {
        result = identify_drive();
    }
    kapi_mutex_unlock(&channel_lock);
    return result;
}

uint32_t ata_sector_count(void)
{
    return __atomic_load_n(&sectors, __ATOMIC_ACQUIRE);
}

static enum ata_result read_chunk(uint32_t lba, uint32_t count, uint8_t *buffer)
{
    outb(command_port + ATA_DEVICE,
         ATA_DEVICE_MASTER | ATA_DEVICE_LBA | (lba >> 24));
    settle();
    enum ata_result result = wait_status(ATA_SR_DRDY, ATA_SR_DRQ, false);
    if (result != ATA_OK) {
        return result;
    }

    outb(command_port + ATA_FEATURES, 0);
    outb(command_port + ATA_COUNT, (uint8_t)count); /* 0 encodes 256 */
    outb(command_port + ATA_LBA_LOW, lba);
    outb(command_port + ATA_LBA_MID, lba >> 8);
    outb(command_port + ATA_LBA_HIGH, lba >> 16);
    outb(command_port + ATA_COMMAND, ATA_CMD_READ);
    settle();

    for (uint32_t i = 0; i < count; i++) {
        result = wait_status(ATA_SR_DRQ, 0, true);
        if (result != ATA_OK) {
            return result;
        }
        read_sector(buffer);
        buffer += ATA_SECTOR_SIZE;
    }
    return wait_status(0, ATA_SR_DRQ, true);
}

enum ata_result ata_read_sectors(uint32_t lba, uint32_t count, void *buffer)
{
    if (!count || !buffer || count > (UINTPTR_MAX - (uintptr_t)buffer) /
                                     ATA_SECTOR_SIZE) {
        return ATA_RANGE;
    }
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);

    uint32_t capacity = ata_sector_count();
    enum ata_result result = ATA_OK;
    if (!capacity) {
        result = ATA_ABSENT;
    } else if (lba >= capacity || count > capacity - lba) {
        result = ATA_RANGE;
    } else {
        uint8_t *out = buffer;
        while (count) {
            uint32_t chunk = count < ATA_READ_MAX_SECTORS ? count :
                                                            ATA_READ_MAX_SECTORS;
            result = read_chunk(lba, chunk, out);
            if (result != ATA_OK) {
                break;
            }
            lba += chunk;
            count -= chunk;
            out += chunk * ATA_SECTOR_SIZE;
        }
    }
    kapi_mutex_unlock(&channel_lock);
    return result;
}

const char *ata_result_string(enum ata_result result)
{
    switch (result) {
    case ATA_OK: return "OK";
    case ATA_ABSENT: return "no primary ATA disk";
    case ATA_UNSUPPORTED: return "unsupported ATA controller or disk";
    case ATA_TIMEOUT: return "ATA timeout";
    case ATA_IO_ERROR: return "ATA I/O error";
    case ATA_RANGE: return "invalid ATA read range";
    case ATA_BUSY: return "ATA channel busy";
    case ATA_LOCKED: return "ATA disk is locked";
    }
    return "unknown ATA result";
}
