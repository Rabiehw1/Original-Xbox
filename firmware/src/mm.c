/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Supervisor identity paging and contiguous page allocation.
 * 32-bit page structure and protection bits: Intel SDM Vol. 3A, Paging.
 * Address ranges: linker.ld, the PCI BAR allocator, and the XboxDevWiki
 * memory map. The framebuffer remains at its existing physical address.
 */
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "mm.h"

#define BOOT_RAM_BYTES   (1u << 20)
#define MMIO_START       0xE0000000u
#define FLASH_START      0xFF000000u
#define FLASH_BYTES      (16u << 20)

#define CR0_WP           (1u << 16)
#define CR0_PG           (1u << 31)
#define PTE_PRESENT      (1u << 0)
#define PTE_WRITE        (1u << 1)
#define PTE_PWT          (1u << 3)
#define PTE_PCD          (1u << 4)
#define TABLE_ENTRIES    1024u
#define PAGE_MASK        (MM_PAGE_SIZE - 1u)

/* A nonzero run length identifies its first page. The sentinel marks pages
 * within a run and pages held permanently by the kernel page tables. */
static uint16_t run_lengths[MM_MAX_RAM_BYTES / MM_PAGE_SIZE];
static uint32_t first_page;
static uint32_t end_page;
static uint32_t available_pages;
static uint32_t *directory;
static int initialized;

extern uint8_t __firmware_ram_start[];
extern uint8_t __stack_top[];

static void zero_pages(void *address, uint32_t count)
{
    uint32_t *words = address;
    uint32_t word_count = count * (MM_PAGE_SIZE / sizeof(*words));

    for (uint32_t i = 0; i < word_count; i++) {
        words[i] = 0;
    }
}

static void mark_run(uint32_t first, uint32_t count)
{
    run_lengths[first] = count;
    for (uint32_t i = first + 1; i < first + count; i++) {
        run_lengths[i] = UINT16_MAX;
    }
    available_pages -= count;
}

static uint32_t take_run(uint32_t count)
{
    uint32_t length = 0;

    if (count == 0 || count > available_pages) {
        return 0;
    }
    for (uint32_t step = 0; step < end_page - first_page; step++) {
        /* Keep the fixed-base title range clear in storage builds. */
        uint32_t i = STORAGE_DEMO ? end_page - 1 - step : first_page + step;
        if (run_lengths[i]) {
            length = 0;
            continue;
        }
        if (++length == count) {
            uint32_t first = STORAGE_DEMO ? i : i - (count - 1);
            mark_run(first, count);
            return first;
        }
    }
    return 0;
}

static uint32_t *allocate_table(void)
{
    uint32_t page = take_run(1);
    if (page == 0) {
        return NULL;
    }

    run_lengths[page] = UINT16_MAX;
    uint32_t *table = (uint32_t *)(page * MM_PAGE_SIZE);
    zero_pages(table, 1);
    return table;
}

/* Map pages virtual addresses from start onto physical addresses from
 * physical. */
static int map_range(uint32_t start, uint32_t physical, uint32_t pages,
                     uint32_t flags)
{
    for (uint32_t i = 0; i < pages; i++) {
        uint32_t address = start + i * MM_PAGE_SIZE;
        uint32_t directory_index = address >> 22;
        uint32_t *table;

        if (directory[directory_index] & PTE_PRESENT) {
            table = (uint32_t *)(directory[directory_index] & ~PAGE_MASK);
        } else {
            table = allocate_table();
            if (!table) {
                return -1;
            }
            directory[directory_index] = (uint32_t)table |
                                         PTE_PRESENT | PTE_WRITE;
        }
        uint32_t table_index = (address / MM_PAGE_SIZE) % TABLE_ENTRIES;
        table[table_index] = (physical + i * MM_PAGE_SIZE) | PTE_PRESENT | flags;
    }
    return 0;
}

static int map_identity(uint32_t start, uint32_t pages, uint32_t flags)
{
    return map_range(start, start, pages, flags);
}

/* The console maps all of physical RAM again at 0x80000000 (xboxdevwiki
 * memory map); titles' GPU and audio drivers address shared memory there. */
#define PHYSICAL_ALIAS 0x80000000u

static uint32_t total_ram;

int mm_init(uint32_t ram_bytes, uint32_t reserved_top_bytes)
{
    uint32_t flags = cpu_irq_save();
    uint32_t firmware_first = (uint32_t)__firmware_ram_start / MM_PAGE_SIZE;
    uint32_t firmware_end = (uint32_t)__stack_top / MM_PAGE_SIZE;
    int result = -1;

    if (initialized || ram_bytes <= BOOT_RAM_BYTES ||
        ram_bytes > MM_MAX_RAM_BYTES ||
        ((ram_bytes | reserved_top_bytes) & PAGE_MASK) != 0 ||
        reserved_top_bytes >= ram_bytes - BOOT_RAM_BYTES ||
        (uint32_t)__stack_top > ram_bytes - reserved_top_bytes) {
        goto out;
    }

    first_page = BOOT_RAM_BYTES / MM_PAGE_SIZE;
    end_page = (ram_bytes - reserved_top_bytes) / MM_PAGE_SIZE;
    available_pages = end_page - first_page;
    /* Protect firmware globals and the boot stack before allocating the
     * page directory and tables. The low XBE window is below first_page. */
    for (uint32_t page = firmware_first; page < firmware_end; page++) {
        run_lengths[page] = UINT16_MAX;
    }
    available_pages -= firmware_end - firmware_first;
    directory = allocate_table();

    if (!directory ||
        map_identity(MM_PAGE_SIZE, ram_bytes / MM_PAGE_SIZE - 1,
                     PTE_WRITE) != 0 ||
        map_identity(MMIO_START, (FLASH_START - MMIO_START) / MM_PAGE_SIZE,
                     PTE_WRITE | PTE_PWT | PTE_PCD) != 0 ||
        map_identity(FLASH_START, FLASH_BYTES / MM_PAGE_SIZE, 0) != 0 ||
        map_range(PHYSICAL_ALIAS, 0, ram_bytes / MM_PAGE_SIZE, PTE_WRITE) != 0) {
        /* A failed init never enables paging. Return the internal pages so
         * the caller can retry with a corrected layout. */
        for (uint32_t i = first_page; i < end_page; i++) {
            run_lengths[i] = 0;
        }
        available_pages = 0;
        directory = NULL;
        goto out;
    }

    __asm__ volatile("mov %0, %%cr3" : : "r"(directory) : "memory");
    write_cr0(read_cr0() | CR0_PG | CR0_WP);
    initialized = 1;
    total_ram = ram_bytes;
    result = 0;

out:
    cpu_irq_restore(flags);
    return result;
}

void *mm_alloc_pages(uint32_t count)
{
    uint32_t flags = cpu_irq_save();
    uint32_t page = take_run(count);
    cpu_irq_restore(flags);

    if (page == 0) {
        return NULL;
    }

    void *address = (void *)(page * MM_PAGE_SIZE);
    zero_pages(address, count);
    return address;
}

void *mm_alloc_pages_at(uint32_t address, uint32_t count)
{
    void *pages = NULL;
    uint32_t first = address / MM_PAGE_SIZE;
    uint32_t flags = cpu_irq_save();

    if (!initialized || (address & PAGE_MASK) != 0 || !count ||
        first < first_page || first >= end_page || count > end_page - first ||
        count > available_pages) {
        goto out;
    }
    for (uint32_t i = first; i < first + count; i++) {
        if (run_lengths[i]) {
            goto out;
        }
    }
    mark_run(first, count);
    pages = (void *)address;

out:
    cpu_irq_restore(flags);
    if (pages) {
        zero_pages(pages, count);
    }
    return pages;
}

void *mm_alloc_pages_between(uint32_t count, uint32_t lowest, uint32_t highest,
                             uint32_t alignment)
{
    if (!count || lowest > highest || alignment < MM_PAGE_SIZE ||
        (alignment & (alignment - 1))) {
        return NULL;
    }
    uint32_t flags = cpu_irq_save();
    uint32_t low = lowest / MM_PAGE_SIZE + ((lowest & PAGE_MASK) != 0);
    uint32_t high = highest / MM_PAGE_SIZE + ((highest & PAGE_MASK) == PAGE_MASK);
    if (low < first_page) {
        low = first_page;
    }
    if (high > end_page) {
        high = end_page;
    }
    void *result = NULL;
    if (initialized && high > low && count <= high - low && count <= available_pages) {
        uint32_t stride = alignment / MM_PAGE_SIZE;
        uint32_t first = (high - count) & ~(stride - 1);
        while (first >= low) {
            uint32_t i = 0;
            while (i < count && !run_lengths[first + i]) {
                i++;
            }
            if (i == count) {
                mark_run(first, count);
                result = (void *)(first * MM_PAGE_SIZE);
                break;
            }
            if (first < stride) {
                break;
            }
            first -= stride;
        }
    }
    cpu_irq_restore(flags);
    if (result) {
        zero_pages(result, count);
    }
    return result;
}

void mm_set_page_access(uint32_t address, bool present, bool writable, bool uncached)
{
    uint32_t *table = (uint32_t *)(directory[address >> 22] & ~PAGE_MASK);
    table[(address / MM_PAGE_SIZE) % TABLE_ENTRIES] =
        address | (present ? PTE_PRESENT : 0) | (writable ? PTE_WRITE : 0) |
        (uncached ? PTE_PCD | PTE_PWT : 0);
    __asm__ volatile("invlpg (%0)" :: "r"(address) : "memory");
}

int mm_free_pages(void *ptr, uint32_t count)
{
    uint32_t address = (uint32_t)ptr;
    uint32_t first = address / MM_PAGE_SIZE;
    uint32_t flags = cpu_irq_save();
    int result = -1;

    if (initialized && (address & PAGE_MASK) == 0 &&
        first >= first_page && first < end_page &&
        count > 0 && count <= end_page - first && run_lengths[first] == count) {
        for (uint32_t i = first; i < first + count; i++) {
            run_lengths[i] = 0;
        }
        available_pages += count;
        result = 0;
    }

    cpu_irq_restore(flags);
    return result;
}

static bool ram_range_access(uint32_t address, uint32_t size, uint32_t mask)
{
    uint32_t limit = end_page * MM_PAGE_SIZE;
    if (!initialized || !size || address < MM_PAGE_SIZE ||
        address >= limit || size > limit - address) {
        return false;
    }
    uint32_t first = address / MM_PAGE_SIZE;
    uint32_t last = (address + size - 1) / MM_PAGE_SIZE;
    for (uint32_t page = first; page <= last; page++) {
        uint32_t pde = directory[page / TABLE_ENTRIES];
        if (!(pde & PTE_PRESENT)) {
            return false;
        }
        const uint32_t *table = (const uint32_t *)(pde & ~PAGE_MASK);
        if ((table[page % TABLE_ENTRIES] & mask) != mask) {
            return false;
        }
    }
    return true;
}

bool mm_ram_range_present(uint32_t address, uint32_t size)
{
    return ram_range_access(address, size, PTE_PRESENT);
}

bool mm_ram_range_writable(uint32_t address, uint32_t size)
{
    return ram_range_access(address, size, PTE_PRESENT | PTE_WRITE);
}

uint32_t mm_free_page_count(void)
{
    uint32_t flags = cpu_irq_save();
    uint32_t count = available_pages;
    cpu_irq_restore(flags);
    return count;
}

uint32_t mm_free_bytes_at(uint32_t address)
{
    uint32_t flags = cpu_irq_save();
    uint32_t first = address / MM_PAGE_SIZE;
    uint32_t page = first;
    if (initialized && !(address & PAGE_MASK) && first >= first_page) {
        while (page < end_page && !run_lengths[page]) {
            page++;
        }
    }
    cpu_irq_restore(flags);
    return (page - first) * MM_PAGE_SIZE;
}

int mm_self_test(void)
{
    uint32_t before = mm_free_page_count();
    uint32_t *pages = mm_alloc_pages(2);
    if (!pages) {
        return -1;
    }

    uint32_t words = 2 * MM_PAGE_SIZE / sizeof(*pages);
    volatile uint32_t *memory = pages;
    memory[0] = 0x5A5AA5A5u;
    memory[words - 1] = 0xA5A55A5Au;
    if (memory[0] != 0x5A5AA5A5u || memory[words - 1] != 0xA5A55A5Au ||
        mm_alloc_pages_at((uint32_t)pages, 1) != NULL ||
        mm_free_pages(pages, 1) == 0 ||
        mm_free_pages(pages + words / 2, 1) == 0 ||
        mm_free_pages(pages, 2) != 0 ||
        mm_free_pages(pages, 2) == 0) {
        return -1;
    }

    pages = mm_alloc_pages_at((uint32_t)pages, 2);
    if (!pages) {
        return -1;
    }
    int result = 0;
    for (uint32_t i = 0; i < words; i++) {
        if (pages[i] != 0) {
            result = -1;
            break;
        }
    }
    if (mm_free_pages(pages, 2) != 0 || mm_free_page_count() != before) {
        return -1;
    }
    return result;
}

uint32_t mm_ram_bytes(void)
{
    return total_ram;
}
