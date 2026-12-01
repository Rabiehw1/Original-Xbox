/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Read-only primary-master ATA PIO.
 * T13 ATA/ATAPI-6 (1410D rev. 3a) specifies the task file, PIO data-in,
 * IDENTIFY DEVICE, and READ SECTORS. ATA8-ACS defines IDENTIFY words
 * 106 and 117â€“118 for the logical sector size. The PCI IDE Controller
 * Specification defines the compatibility ports and native-mode BARs.
 * The Xbox IDE controller ID is documented in the public PCI ID database
 * and used by the emulated device in hw/ide/piix.c.
 */
#include <stdbool.h>

#include "ata.h"
#include "console.h"
#include "io.h"
#include "kapi.h"
#include "kheap.h"
#include "mm.h"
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
#define ATA_CTL_SRST 0x04
#define ATA_DEVICE_MASTER 0xA0
#define ATA_DEVICE_SLAVE 0xB0
#define ATA_CMD_PACKET 0xA0
#define ATA_CMD_IDENTIFY_PACKET 0xA1
#define ATA_DEVICE_LBA 0x40
#define ATA_CMD_READ 0x20
#define ATA_CMD_WRITE 0x30
#define ATA_CMD_WRITE_DMA 0xCA
#define ATA_CMD_FLUSH_CACHE 0xE7
#define ATA_CMD_IDENTIFY 0xEC

#define ATA_LBA28_SECTORS (1u << 28)
#define ATA_READ_MAX_SECTORS 256u
#define ATA_POLL_TIMEOUT_MS 5000u
#define ATA_POLL_LIMIT 8000000u

static uint16_t command_port;
static uint16_t control_port;
static uint16_t dma_port;
static bool disk_supports_dma;
static uint32_t sectors;
/* One transfer at a time: other callers wait their turn (any task). */
static struct kapi_mutex channel_lock;

enum {
    DMA_COMMAND = 0, DMA_STATUS = 2, DMA_TABLE = 4,
    DMA_START = 1, DMA_ACTIVE = 1, DMA_ERROR = 2, DMA_INTERRUPT = 4,
};

/* Page alignment keeps the descriptor and the transfer within the IDE
 * bus master's 64 KiB boundary. The ATA channel lock owns both pages. */
static uint32_t *dma_table;
static uint8_t *dma_buffer;

/* Shared, clean read cache under channel_lock. HDD sectors and DVD blocks
 * occupy separate tags. Large HDD reads retain the multi-sector PIO path. */
#define DVD_CACHE_TAG (1u << 31)
struct cache_page {
    uint8_t *data;
    uint32_t tag;
    uint8_t valid;
};
static struct cache_page *cache;
static uint32_t cache_count;

uint32_t ata_cache_pages(void)
{
    return __atomic_load_n(&cache_count, __ATOMIC_RELAXED);
}

bool ata_set_cache_pages(uint32_t pages)
{
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    uint32_t old = ata_cache_pages();
    if (pages > old) {
        if (pages - old > mm_free_page_count()) {
            goto failed;
        }
        struct cache_page *grown = kmalloc(pages * sizeof(*grown));
        if (!grown) {
            goto failed;
        }
        for (uint32_t i = 0; i < old; i++) {
            grown[i] = cache[i];
        }
        for (uint32_t i = old; i < pages; i++) {
            grown[i] = (struct cache_page){ .data = mm_alloc_pages(1) };
            if (!grown[i].data) {
                while (i > old) {
                    mm_free_pages(grown[--i].data, 1);
                }
                kfree(grown);
                goto failed;
            }
        }
        kfree(cache);
        cache = grown;
    } else {
        for (uint32_t i = pages; i < old; i++) {
            mm_free_pages(cache[i].data, 1);
        }
        if (!pages) {
            kfree(cache);
            cache = NULL;
        }
    }
    __atomic_store_n(&cache_count, pages, __ATOMIC_RELAXED);
    kapi_mutex_unlock(&channel_lock);
    return true;

failed:
    kapi_mutex_unlock(&channel_lock);
    return false;
}

static void invalidate_blocks(uint32_t first_tag, uint32_t last_tag)
{
    for (uint32_t i = 0; i < cache_count; i++) {
        if (cache[i].valid && cache[i].tag >= first_tag && cache[i].tag <= last_tag) {
            cache[i].valid = 0;
        }
    }
}

void ata_invalidate_cache(void)
{
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    invalidate_blocks(0, UINT32_MAX);
    kapi_mutex_unlock(&channel_lock);
}

/* Each valid bit describes one block of this device within the page. */
static struct cache_page *cache_slot(uint32_t tag)
{
    if (!cache_count) {
        return NULL;
    }
    struct cache_page *slot = &cache[tag % cache_count];
    if (slot->tag != tag) {
        slot->tag = tag;
        slot->valid = 0;
    }
    return slot;
}

static bool cache_hit(struct cache_page *slot, unsigned block, unsigned bytes, void *out)
{
    if (!slot || !(slot->valid & (1u << block))) {
        return false;
    }
    __builtin_memcpy(out, slot->data + block * bytes, bytes);
    return true;
}

static void cache_fill(struct cache_page *slot, unsigned block, unsigned bytes, const void *in)
{
    if (slot) {
        __builtin_memcpy(slot->data + block * bytes, in, bytes);
        slot->valid |= 1u << block;
    }
}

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
    dma_port = 0;
    if (MEMPROFILE_EMULATOR &&
        pci_read16(bus, dev, fn, 0) == NVIDIA_VENDOR) {
        uint32_t bar = pci_read32(bus, dev, fn, PCI_BAR0 + 16);
        uint32_t base = bar & ~15u;
        if ((bar & 1) && base && base <= UINT16_MAX - 15) {
            pci_cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
            pci_write32(bus, dev, fn, PCI_COMMAND, pci_cmd | PCI_CMD_MASTER);
            if (pci_read16(bus, dev, fn, PCI_COMMAND) & PCI_CMD_MASTER) {
                dma_port = (uint16_t)base;
            }
        }
    }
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

static void read_words(uint8_t *buffer, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i += 2) {
        uint16_t data;
        __asm__ volatile("inw %1, %0"
                         : "=a"(data) : "Nd"((uint16_t)(command_port + ATA_DATA)));
        buffer[i] = data;
        if (i + 1 < bytes) {
            buffer[i + 1] = data >> 8;
        }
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
    read_words((uint8_t *)identify, sizeof(identify));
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
    disk_supports_dma = (identify[49] & (1u << 8)) != 0;
    __atomic_store_n(&sectors, capacity < ATA_LBA28_SECTORS ? capacity :
                                             ATA_LBA28_SECTORS, __ATOMIC_RELEASE);
    return ATA_OK;
}

enum ata_result ata_init(void)
{
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    invalidate_blocks(0, DVD_CACHE_TAG - 1);
    disk_supports_dma = false;
    __atomic_store_n(&sectors, 0, __ATOMIC_RELAXED);
    enum ata_result result = configure_ports();
    if (result == ATA_OK) {
        result = identify_drive();
    }
    if (result == ATA_OK && dma_port && disk_supports_dma && !dma_table) {
        dma_table = mm_alloc_pages(2);
        if (dma_table) {
            dma_buffer = (uint8_t *)dma_table + MM_PAGE_SIZE;
        }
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
        read_words(buffer, ATA_SECTOR_SIZE);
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
    } else if (count == 1 && cache_count) {
        unsigned per_page = MM_PAGE_SIZE / ATA_SECTOR_SIZE;
        struct cache_page *slot = cache_slot(lba / per_page);
        unsigned block = lba % per_page;
        if (!cache_hit(slot, block, ATA_SECTOR_SIZE, buffer)) {
            result = read_chunk(lba, 1, buffer);
            if (result == ATA_OK) {
                cache_fill(slot, block, ATA_SECTOR_SIZE, buffer);
            }
        }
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

/* PIO WRITE SECTORS (ATA/ATAPI-6, 0x30): one DRQ block per sector. */
static enum ata_result write_chunk(uint32_t lba, uint32_t count,
                                   const uint8_t *buffer)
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
    outb(command_port + ATA_COMMAND, ATA_CMD_WRITE);
    settle();

    for (uint32_t i = 0; i < count; i++) {
        result = wait_status(ATA_SR_DRQ, 0, true);
        if (result != ATA_OK) {
            return result;
        }
        unsigned words = ATA_SECTOR_SIZE / 2;
        __asm__ volatile("cld; rep outsw"
                         : "+S"(buffer), "+c"(words)
                         : "d"((uint16_t)(command_port + ATA_DATA))
                         : "memory", "cc");
        settle();
    }
    return wait_status(0, ATA_SR_DRQ, true);
}

static enum ata_result write_dma_page(uint32_t lba, uint32_t count,
                                      const uint8_t *buffer)
{
    uint32_t bytes = count * ATA_SECTOR_SIZE;
    __builtin_memcpy(dma_buffer, buffer, bytes);
    dma_table[0] = mm_physical((uintptr_t)dma_buffer);
    dma_table[1] = bytes | 0x80000000u; /* end of descriptor table */
    __asm__ volatile("" ::: "memory");

    outb(command_port + ATA_DEVICE,
         ATA_DEVICE_MASTER | ATA_DEVICE_LBA | (lba >> 24));
    settle();
    enum ata_result result = wait_status(ATA_SR_DRDY, ATA_SR_DRQ, false);
    if (result != ATA_OK) {
        return result;
    }

    uint8_t drive_flags = inb(dma_port + DMA_STATUS) & 0x60;
    outb(dma_port + DMA_COMMAND, 0);
    outb(dma_port + DMA_STATUS, drive_flags | DMA_ERROR | DMA_INTERRUPT);
    outl(dma_port + DMA_TABLE, mm_physical((uintptr_t)dma_table));
    outb(command_port + ATA_FEATURES, 0);
    outb(command_port + ATA_COUNT, (uint8_t)count);
    outb(command_port + ATA_LBA_LOW, lba);
    outb(command_port + ATA_LBA_MID, lba >> 8);
    outb(command_port + ATA_LBA_HIGH, lba >> 16);
    outb(command_port + ATA_COMMAND, ATA_CMD_WRITE_DMA);
    outb(dma_port + DMA_COMMAND, DMA_START);

    uint32_t start = timer_ticks();
    result = ATA_TIMEOUT;
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++) {
        uint8_t bus_status = inb(dma_port + DMA_STATUS);
        uint8_t disk_status = inb(control_port);
        if ((bus_status & DMA_ERROR) ||
            (!(disk_status & ATA_SR_BSY) && (disk_status & (ATA_SR_ERR | ATA_SR_DF)))) {
            result = ATA_IO_ERROR;
            break;
        }
        if (!(bus_status & DMA_ACTIVE) &&
            !(disk_status & (ATA_SR_BSY | ATA_SR_DRQ))) {
            result = ATA_OK;
            break;
        }
        if (timer_ticks() - start >= ATA_POLL_TIMEOUT_MS) {
            break;
        }
    }
    outb(dma_port + DMA_COMMAND, 0);
    outb(dma_port + DMA_STATUS, drive_flags | DMA_ERROR | DMA_INTERRUPT);
    return result;
}

enum ata_result ata_write_sectors(uint32_t lba, uint32_t count,
                                  const void *buffer)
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
        const uint8_t *in = buffer;
        unsigned per_page = MM_PAGE_SIZE / ATA_SECTOR_SIZE;
        invalidate_blocks(lba / per_page, (lba + count - 1) / per_page);
        while (count) {
            uint32_t chunk = count < ATA_READ_MAX_SECTORS ? count :
                                                            ATA_READ_MAX_SECTORS;
            if (dma_port && disk_supports_dma && dma_table && count >= per_page) {
                chunk = per_page;
                result = write_dma_page(lba, chunk, in);
                static bool reported_dma;
                if (!reported_dma) {
                    reported_dma = true;
                    kprintf("  ATA: first bus-master write: %s\n",
                            ata_result_string(result));
                }
            } else {
                result = write_chunk(lba, chunk, in);
            }
            if (result != ATA_OK) {
                break;
            }
            lba += chunk;
            count -= chunk;
            in += chunk * ATA_SECTOR_SIZE;
        }
    }
    kapi_mutex_unlock(&channel_lock);
    return result;
}

/* FLUSH CACHE (0xE7): the drive commits its write cache to the media. */
enum ata_result ata_flush(void)
{
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    enum ata_result result = ata_sector_count() ? ATA_OK : ATA_ABSENT;
    if (result == ATA_OK) {
        outb(command_port + ATA_DEVICE, ATA_DEVICE_MASTER | ATA_DEVICE_LBA);
        settle();
        result = wait_status(ATA_SR_DRDY, ATA_SR_DRQ, false);
        if (result == ATA_OK) {
            outb(command_port + ATA_COMMAND, ATA_CMD_FLUSH_CACHE);
            settle();
            result = wait_status(0, ATA_SR_DRQ, true);
        }
    }
    kapi_mutex_unlock(&channel_lock);
    return result;
}

/* ATAPI PIO packet data-in on the Xbox primary slave. The task-file
 * registers and channel lock are shared with the primary HDD. */
static enum ata_result packet_read_once(const uint8_t packet[12], uint8_t *buffer,
                                   unsigned bytes, unsigned *actual)
{
    *actual = 0;
    outb(control_port, ATA_CTL_NIEN);
    outb(command_port + ATA_DEVICE, ATA_DEVICE_SLAVE);
    settle();
    enum ata_result result = wait_status(0, ATA_SR_DRQ, false);
    if (result != ATA_OK) {
        return result;
    }
    outb(command_port + ATA_FEATURES, 0);
    unsigned phase_limit = bytes > 65534 ? 65534 : (bytes + 1) & ~1u;
    outb(command_port + ATA_LBA_MID, phase_limit);
    outb(command_port + ATA_LBA_HIGH, phase_limit >> 8);
    outb(command_port + ATA_COMMAND, ATA_CMD_PACKET);
    settle();
    result = wait_status(ATA_SR_DRQ, 0, true);
    if (result != ATA_OK) {
        return result;
    }
    if ((inb(command_port + ATA_COUNT) & 3) != 1) {
        return ATA_IO_ERROR;
    }
    for (unsigned i = 0; i < 12; i += 2) {
        uint16_t word = packet[i] | (uint16_t)packet[i + 1] << 8;
        __asm__ volatile("outw %0, %1"
                         :: "a"(word), "Nd"((uint16_t)(command_port + ATA_DATA)));
    }
    settle();

    for (;;) {
        result = wait_status(0, 0, true);
        if (result != ATA_OK) {
            return result;
        }
        unsigned reason = inb(command_port + ATA_COUNT) & 3;
        if (!(inb(control_port) & ATA_SR_DRQ)) {
            return reason == 3 ? ATA_OK : ATA_IO_ERROR;
        }
        unsigned chunk = inb(command_port + ATA_LBA_MID) |
                         (unsigned)inb(command_port + ATA_LBA_HIGH) << 8;
        if (reason != 2 || !chunk || chunk > bytes - *actual) {
            return ATA_IO_ERROR;
        }
        read_words(buffer + *actual, chunk);
        *actual += chunk;
    }
}

static enum ata_result packet_transfer(const uint8_t packet[12], uint8_t *buffer,
                                       unsigned bytes, unsigned *actual)
{
    enum ata_result result = packet_read_once(packet, buffer, bytes, actual);
    if (result != ATA_OK && result != ATA_ABSENT &&
        (inb(control_port) & (ATA_SR_BSY | ATA_SR_DRQ))) {
        /* The caller owns the channel. Clear a stalled packet before retry. */
        outb(control_port, ATA_CTL_NIEN | ATA_CTL_SRST);
        sleep_ms(2);
        outb(control_port, ATA_CTL_NIEN);
        sleep_ms(2);
        wait_status(0, ATA_SR_DRQ, false);
    }
    return result;
}

static enum ata_result packet_read(const uint8_t packet[12], uint8_t *buffer,
                                   unsigned bytes)
{
    unsigned actual;
    enum ata_result result = packet_transfer(packet, buffer, bytes, &actual);
    return result == ATA_OK && actual != bytes ? ATA_IO_ERROR : result;
}

static uint32_t be32(const uint8_t *value)
{
    return (uint32_t)value[0] << 24 | (uint32_t)value[1] << 16 |
           (uint32_t)value[2] << 8 | value[3];
}

enum ata_result atapi_capacity(uint32_t *blocks)
{
    static const uint8_t capacity[12] = {0x25};
    static const uint8_t sense[12] = {0x03, 0, 0, 0, 18};
    uint8_t response[18];
    *blocks = 0;

    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    invalidate_blocks(DVD_CACHE_TAG, UINT32_MAX);
    enum ata_result result = configure_ports();
    if (result == ATA_OK) {
        outb(control_port, ATA_CTL_NIEN);
        outb(command_port + ATA_DEVICE, ATA_DEVICE_SLAVE);
        settle();
        result = wait_status(0, ATA_SR_DRQ, false);
    }
    if (result == ATA_OK) {
        outb(command_port + ATA_COMMAND, ATA_CMD_IDENTIFY_PACKET);
        settle();
        result = wait_status(ATA_SR_DRQ, 0, true);
        if (result == ATA_OK) {
            uint8_t identify[ATA_SECTOR_SIZE];
            read_words(identify, sizeof(identify));
            result = wait_status(0, ATA_SR_DRQ, true);
            if (result == ATA_OK && ((identify[0] & 3) || !(identify[1] & 0x80))) {
                result = ATA_UNSUPPORTED;
            }
        }
    }
    if (result == ATA_OK) {
        result = packet_read(capacity, response, 8);
        if (result == ATA_IO_ERROR &&
            packet_read(sense, response, sizeof(response)) == ATA_OK) {
            unsigned key = response[2] & 15;
            if (key == 6) { /* Unit attention after disc insertion. */
                result = packet_read(capacity, response, 8);
            } else if (key == 2 && response[12] == 0x3A) {
                result = ATA_ABSENT; /* No medium. */
            }
        }
    }
    if (result == ATA_OK) {
        uint32_t last = be32(response);
        if (last == UINT32_MAX || be32(response + 4) != ATAPI_BLOCK_SIZE) {
            result = ATA_UNSUPPORTED;
        } else {
            *blocks = last + 1;
        }
    }
    kapi_mutex_unlock(&channel_lock);
    return result;
}

enum ata_result atapi_read_block(uint32_t lba, void *buffer)
{
    /* MMC READ(12), one logical block, using a 12-byte packet. */
    uint8_t read[12] = {0xA8, 0, lba >> 24, lba >> 16, lba >> 8, lba,
                        0, 0, 0, 1};
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    unsigned per_page = MM_PAGE_SIZE / ATAPI_BLOCK_SIZE;
    struct cache_page *slot = cache_slot(DVD_CACHE_TAG | (lba / per_page));
    unsigned block = lba % per_page;
    enum ata_result result = ATA_OK;
    if (!cache_hit(slot, block, ATAPI_BLOCK_SIZE, buffer)) {
        result = packet_read(read, buffer, ATAPI_BLOCK_SIZE);
        if (result == ATA_OK) {
            cache_fill(slot, block, ATAPI_BLOCK_SIZE, buffer);
        } else {
            invalidate_blocks(DVD_CACHE_TAG, UINT32_MAX);
        }
    }
    kapi_mutex_unlock(&channel_lock);
    return result;
}

/* Multi-block DVD reads by IDE bus mastering: one READ(12) packet with
 * the DMA feature bit moves up to 64 KiB without a port access per word.
 * The buffer is 16 separate pages, one descriptor each, so it need not be
 * physically contiguous. Any failure switches DVD reads back to PIO. */
#define DVD_DMA_PAGES 16u
static uint32_t *dvd_dma_table;
static uint8_t *dvd_dma_pages[DVD_DMA_PAGES];
static bool dvd_dma_failed;

static bool dvd_dma_ready(void)
{
    if (dvd_dma_failed || !dma_port) {
        return false;
    }
    if (!dvd_dma_table) {
        uint32_t *table = mm_alloc_pages(1);
        if (!table) {
            dvd_dma_failed = true;
            return false;
        }
        for (unsigned i = 0; i < DVD_DMA_PAGES; i++) {
            dvd_dma_pages[i] = mm_alloc_pages(1);
            if (!dvd_dma_pages[i]) {
                dvd_dma_failed = true;
                return false;
            }
        }
        dvd_dma_table = table;
    }
    return true;
}

static enum ata_result packet_read_dma(uint32_t lba, uint32_t count)
{
    uint32_t bytes = count * ATAPI_BLOCK_SIZE;
    uint32_t pages = (bytes + MM_PAGE_SIZE - 1) / MM_PAGE_SIZE;
    for (uint32_t i = 0; i < pages; i++) {
        uint32_t left = bytes - i * MM_PAGE_SIZE;
        dvd_dma_table[i * 2] = mm_physical((uintptr_t)dvd_dma_pages[i]);
        dvd_dma_table[i * 2 + 1] = (left < MM_PAGE_SIZE ? left : MM_PAGE_SIZE) |
                                   (i + 1 == pages ? 0x80000000u : 0);
    }
    __asm__ volatile("" ::: "memory");

    uint8_t packet[12] = {0xA8, 0, lba >> 24, lba >> 16, lba >> 8, lba,
                          count >> 24, count >> 16, count >> 8, count};
    outb(control_port, ATA_CTL_NIEN);
    outb(command_port + ATA_DEVICE, ATA_DEVICE_SLAVE);
    settle();
    enum ata_result result = wait_status(0, ATA_SR_DRQ, false);
    if (result != ATA_OK) {
        return result;
    }
    uint8_t drive_flags = inb(dma_port + DMA_STATUS) & 0x60;
    outb(dma_port + DMA_COMMAND, 0);
    outb(dma_port + DMA_STATUS, drive_flags | DMA_ERROR | DMA_INTERRUPT);
    outl(dma_port + DMA_TABLE, mm_physical((uintptr_t)dvd_dma_table));
    outb(command_port + ATA_FEATURES, 1);       /* data by DMA */
    outb(command_port + ATA_LBA_MID, 0);
    outb(command_port + ATA_LBA_HIGH, 0);
    outb(command_port + ATA_COMMAND, ATA_CMD_PACKET);
    settle();
    result = wait_status(ATA_SR_DRQ, 0, true);
    if (result != ATA_OK) {
        return result;
    }
    if ((inb(command_port + ATA_COUNT) & 3) != 1) {
        return ATA_IO_ERROR;
    }
    for (unsigned i = 0; i < 12; i += 2) {
        uint16_t word = packet[i] | (uint16_t)packet[i + 1] << 8;
        __asm__ volatile("outw %0, %1"
                         :: "a"(word), "Nd"((uint16_t)(command_port + ATA_DATA)));
    }
    outb(dma_port + DMA_COMMAND, DMA_START | 0x08); /* device to memory */

    uint32_t start = timer_ticks();
    result = ATA_TIMEOUT;
    for (uint32_t i = 0; i < ATA_POLL_LIMIT; i++) {
        uint8_t bus_status = inb(dma_port + DMA_STATUS);
        uint8_t disk_status = inb(control_port);
        if ((bus_status & DMA_ERROR) ||
            (!(disk_status & ATA_SR_BSY) && (disk_status & (ATA_SR_ERR | ATA_SR_DF)))) {
            result = ATA_IO_ERROR;
            break;
        }
        if (!(bus_status & DMA_ACTIVE) &&
            !(disk_status & (ATA_SR_BSY | ATA_SR_DRQ))) {
            result = ATA_OK;
            break;
        }
        if (timer_ticks() - start >= ATA_POLL_TIMEOUT_MS) {
            break;
        }
    }
    outb(dma_port + DMA_COMMAND, 0);
    outb(dma_port + DMA_STATUS, drive_flags | DMA_ERROR | DMA_INTERRUPT);
    outb(command_port + ATA_FEATURES, 0);
    if (result == ATA_OK && (inb(command_port + ATA_COUNT) & 3) != 3) {
        result = ATA_IO_ERROR;
    }
    return result;
}

enum ata_result atapi_read_blocks(uint32_t lba, uint32_t count, void *buffer)
{
    uint8_t *out = buffer;
    while (count) {
        uint32_t chunk = count < ATAPI_READ_MAX_BLOCKS ? count :
                                                         ATAPI_READ_MAX_BLOCKS;
        enum ata_result result = ATA_IO_ERROR;
        kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
        if (chunk > 1 && dvd_dma_ready()) {
            result = packet_read_dma(lba, chunk);
            if (result == ATA_OK) {
                for (uint32_t i = 0; i < chunk * ATAPI_BLOCK_SIZE; i += MM_PAGE_SIZE) {
                    uint32_t n = chunk * ATAPI_BLOCK_SIZE - i;
                    __builtin_memcpy(out + i, dvd_dma_pages[i / MM_PAGE_SIZE],
                                     n < MM_PAGE_SIZE ? n : MM_PAGE_SIZE);
                }
            } else {
                dvd_dma_failed = true;
                kprintf("  ATA: DVD bus-master read failed (%s); using PIO\n",
                        ata_result_string(result));
                if (inb(control_port) & (ATA_SR_BSY | ATA_SR_DRQ)) {
                    outb(control_port, ATA_CTL_NIEN | ATA_CTL_SRST);
                    sleep_ms(2);
                    outb(control_port, ATA_CTL_NIEN);
                    sleep_ms(2);
                    wait_status(0, ATA_SR_DRQ, false);
                }
            }
        }
        kapi_mutex_unlock(&channel_lock);
        if (result != ATA_OK) {
            /* PIO, a block at a time through the cache. */
            for (uint32_t i = 0; i < chunk; i++) {
                result = atapi_read_block(lba + i, out + i * ATAPI_BLOCK_SIZE);
                if (result != ATA_OK) {
                    return result;
                }
            }
        }
        lba += chunk;
        count -= chunk;
        out += chunk * ATAPI_BLOCK_SIZE;
    }
    return ATA_OK;
}

enum ata_result atapi_data_in(const uint8_t packet[12], void *buffer,
                              unsigned bytes, unsigned *actual,
                              bool *check, uint8_t sense[3])
{
    static const uint8_t request_sense[12] = {0x03, 0, 0, 0, 18};
    uint8_t response[18];
    sense[0] = sense[1] = sense[2] = 0;
    kapi_mutex_lock(&channel_lock, KAPI_WAIT_FOREVER);
    enum ata_result result = packet_transfer(packet, buffer, bytes, actual);
    *check = result == ATA_IO_ERROR && (inb(control_port) & ATA_SR_ERR);
    if (*check && packet[0] == 0x5a && (packet[2] & 0x3f) == 0x3e &&
        packet_read(request_sense, response, sizeof(response)) == ATA_OK &&
        ((response[0] & 0x7f) == 0x70 || (response[0] & 0x7f) == 0x71)) {
        sense[0] = response[2] & 15;
        sense[1] = response[12];
        sense[2] = response[13];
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
