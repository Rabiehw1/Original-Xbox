/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Supervisor identity paging and contiguous page allocation.
 * 32-bit page structure and protection bits: Intel SDM Vol. 3A, Paging.
 * Address ranges: linker.ld, the PCI BAR allocator, and the XboxDevWiki
 * memory map. The framebuffer remains at its existing physical address.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "kernel-image.h"
#include "mm.h"
#include "mm-compact.h"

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
#define PDE_LARGE        (1u << 7)
#define TABLE_ENTRIES    1024u
#define PAGE_MASK        (MM_PAGE_SIZE - 1u)

/* A run starts with its length. UINT16_MAX marks interior and permanent
 * pages. MOVABLE_PAGE marks a single private virtual backing page. */
static uint16_t run_lengths[MM_MAX_RAM_BYTES / MM_PAGE_SIZE] FW_PRIVATE_BSS;
static uint32_t first_page;
static uint32_t end_page;
static uint32_t available_pages;
uint16_t mm_page_protect[MM_MAX_RAM_BYTES / MM_PAGE_SIZE] FW_PRIVATE_BSS;
#define PTE_ZERO         (1u << 9)
#define PTE_READABLE     (1u << 10)
#define DMA_PINNED_PAGE (UINT16_MAX - 2u)
#define DMA_RETIRED_PAGE (UINT16_MAX - 3u)
#define DMA_EXPOSED_PAGE (UINT16_MAX - 4u)

static uint32_t *directory;
static uint32_t *system_ptes;
static int initialized;
static uint32_t image_start, image_pages;

static bool remapped_image_address(uint32_t address)
{
    return address - image_start < image_pages * MM_PAGE_SIZE;
}

/* A complete failed search gives an upper bound for later requests in the
 * same range. Allocating pages can only reduce it. Freeing pages clears it. */
static struct {
    uint32_t low, high, stride, longest;
} failed_range;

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

/* Pages of exited title threads (their stacks and TLS) are held back for a
 * while before reuse, oldest released first. A title can still read what a
 * thread it has finished with left behind, as freed memory keeps its
 * contents for a while on the console; 007: Everything or Nothing follows a
 * record on its first movie thread's stack when it starts the next one.
 * Held pages count as free, and any allocation that would otherwise fail
 * releases them first. */
#define HELD_RUNS 16u
#define HELD_PAGES_MAX 512u   /* 2 MiB */
static struct {
    uint32_t first, count;
} held[HELD_RUNS];
static unsigned held_runs;
static uint32_t held_pages;

static void release_run(uint32_t first, uint32_t count)
{
    for (uint32_t i = first; i < first + count; i++) {
        run_lengths[i] = 0;
    }
    available_pages += count;
    failed_range.high = 0;
}

/* A mapping can be removed while a synchronous I/O thread is asleep.
 * The controller owns the frame until the transfer stops. */
static void release_private_backing(uint32_t frame)
{
    if (run_lengths[frame] == DMA_PINNED_PAGE ||
        run_lengths[frame] == DMA_EXPOSED_PAGE) {
        run_lengths[frame] = DMA_RETIRED_PAGE;
    } else {
        release_run(frame, 1);
    }
}

static void release_oldest_held(void)
{
    release_run(held[0].first, held[0].count);
    held_pages -= held[0].count;
    held_runs--;
    for (unsigned i = 0; i < held_runs; i++) {
        held[i] = held[i + 1];
    }
}

/* Returns whether anything was released, so the caller can retry. */
static bool release_held(void)
{
    if (!held_runs) {
        return false;
    }
    while (held_runs) {
        release_oldest_held();
    }
    return true;
}

/* The firmware's own pages (thread stacks and TLS, heap, I/O buffers) go in
 * the smallest free gap that fits, at its top, so they don't split the large
 * runs titles ask for: 007: Everything or Nothing frees its level, starts a
 * movie thread, then asks for 12.8 MiB contiguous. Gaps above 16 MiB come
 * first: below that is where the next title's fixed image goes, and kernel
 * pages can outlive a title (a same-disc reboot keeps the kernel running). */
#define KERNEL_PAGES_FLOOR (0x01000000u / MM_PAGE_SIZE)

static uint32_t best_gap(uint32_t count, uint32_t floor)
{
    uint32_t best_first = 0, best_length = UINT32_MAX;
    uint32_t length = 0;
    uint32_t bottom = floor > first_page ? floor : first_page;
    for (uint32_t i = end_page; i > bottom;) {
        i--;
        bool free = !run_lengths[i] && !remapped_image_address(i * MM_PAGE_SIZE);
        if (free) {
            length++;
            if (i != bottom) {
                continue;
            }
        }
        /* A gap of `length` pages ends here; its lowest page: */
        uint32_t low = free ? i : i + 1;
        if (length >= count && length < best_length) {
            best_length = length;
            best_first = low + length - count;  /* top of the gap */
            if (length == count) {
                break;
            }
        }
        length = 0;
    }
    return best_length == UINT32_MAX ? 0 : best_first;
}

static uint32_t take_run(uint32_t count)
{
    if (count == 0 || count > available_pages + held_pages) {
        return 0;
    }
    do {
        uint32_t first = best_gap(count, KERNEL_PAGES_FLOOR);
        if (!first) {
            first = best_gap(count, first_page);
        }
        if (first) {
            mark_run(first, count);
            return first;
        }
    } while (release_held());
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

/* MMIO and flash have uniform permissions within each 4 MiB region.
 * RAM and both of its aliases still need independently mutable PTEs. */
static int map_devices(void)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    if (!(d & (1u << 3))) {
        return map_identity(MMIO_START, (FLASH_START - MMIO_START) / MM_PAGE_SIZE,
                            PTE_WRITE | PTE_PWT | PTE_PCD) ||
               map_identity(FLASH_START, FLASH_BYTES / MM_PAGE_SIZE, 0);
    }
    for (unsigned i = MMIO_START >> 22; i < TABLE_ENTRIES; i++) {
        uint32_t flags = i < (FLASH_START >> 22) ? PTE_WRITE | PTE_PWT | PTE_PCD : 0;
        directory[i] = (i << 22) | PDE_LARGE | PTE_PRESENT | flags;
    }
    write_cr4(read_cr4() | (1u << 4)); /* CR4.PSE */
    return 0;
}

/* The console maps all of physical RAM again at 0x80000000 (xboxdevwiki
 * memory map); titles' GPU and audio drivers address shared memory there. */
#define PHYSICAL_ALIAS MM_RAM_ALIAS

static uint32_t total_ram;

/* The low title and the high kernel have different images. Keep the
 * physical alias usable for DMA from either image: give the overlapping
 * title pages their own contiguous frames, and share the kernel's live
 * globals with the PE data section. All of its VAs fall in the first MiB
 * of the high mapping, outside the contiguous page allocator. */
static bool map_kernel_image(void)
{
    uint32_t low = KERNEL_IMAGE_BASE - PHYSICAL_ALIAS;
    if (!kernel_image_build((void *)low, BOOT_RAM_BYTES - low)) {
        return false;
    }
    uint32_t pages = kernel_image.size / MM_PAGE_SIZE;
    uint32_t first = take_run(pages);
    if (!first) {
        return false;
    }
    run_lengths[first] = UINT16_MAX;
    zero_pages((void *)(first * MM_PAGE_SIZE), pages);
    uint32_t data = kernel_image.data_rva;
    return map_range(low, first * MM_PAGE_SIZE, pages, PTE_WRITE) == 0 &&
           map_range(KERNEL_IMAGE_BASE, low, data / MM_PAGE_SIZE, 0) == 0 &&
           map_range(KERNEL_IMAGE_BASE + data, kernel_image.data_physical,
                     (kernel_image.size - data) / MM_PAGE_SIZE, PTE_WRITE) == 0;
}

/* One PTE per potentially resident system page (64 KiB on a retail Xbox). */
static bool init_system_window(uint32_t ram_bytes)
{
    uint32_t bytes_per_table = MM_PAGE_SIZE * TABLE_ENTRIES;
    unsigned tables = (ram_bytes + bytes_per_table - 1) / bytes_per_table;
    uint32_t first = take_run(tables);
    if (!first) {
        return false;
    }
    system_ptes = (uint32_t *)(first * MM_PAGE_SIZE);
    zero_pages(system_ptes, tables);
    for (unsigned i = 0; i < tables; i++) {
        directory[(MM_SYSTEM_BASE >> 22) + i] =
            ((first + i) * MM_PAGE_SIZE) | PTE_PRESENT | PTE_WRITE;
    }
    return true;
}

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
        map_devices() != 0 ||
        map_range(PHYSICAL_ALIAS, 0, ram_bytes / MM_PAGE_SIZE, PTE_WRITE) != 0 ||
        !init_system_window(ram_bytes) || !map_kernel_image()) {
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
#if MEMPROFILE_EMULATOR
    /* The boot reservation is provisional until the size of the synthetic
     * kernel image is known. Its last page is the actual low RAM boundary. */
    uint32_t kernel_end_page = (KERNEL_IMAGE_BASE - PHYSICAL_ALIAS + kernel_image.size) / MM_PAGE_SIZE;
    if (kernel_end_page < first_page) {
        available_pages += first_page - kernel_end_page;
        first_page = kernel_end_page;
    }
#endif
    result = 0;

out:
    cpu_irq_restore(flags);
    return result;
}

uint32_t mm_low_ram_limit(void)
{
    return first_page * MM_PAGE_SIZE;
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

bool mm_resize_top_reserve(uint32_t bytes)
{
    if (!initialized || (bytes & PAGE_MASK) || bytes > total_ram - (uintptr_t)__stack_top) {
        return false;
    }
    uint32_t limit = (total_ram - bytes) / MM_PAGE_SIZE;
    uint32_t flags = cpu_irq_save();
    for (uint32_t page = limit; page < end_page; page++) {
        if (run_lengths[page]) {
            if (release_held()) {
                page = limit - 1;   /* look again */
                continue;
            }
            cpu_irq_restore(flags);
            return false;
        }
    }
    available_pages = available_pages + limit - end_page;
    if (end_page != limit) {
        failed_range.high = 0;
    }
    end_page = limit;
    cpu_irq_restore(flags);
    return true;
}

void *mm_alloc_pages_at(uint32_t address, uint32_t count)
{
    void *pages = NULL;
    uint32_t first = address / MM_PAGE_SIZE;
    uint32_t flags = cpu_irq_save();

    if (!initialized || (address & PAGE_MASK) != 0 || !count ||
        first < first_page || first >= end_page || count > end_page - first ||
        count > available_pages + held_pages) {
        goto out;
    }
    for (uint32_t i = first; i < first + count; i++) {
        if (remapped_image_address(i * MM_PAGE_SIZE)) {
            goto out;
        }
        if (run_lengths[i]) {
            if (release_held()) {
                i = first - 1;  /* look again */
                continue;
            }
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

/* The large bottom-up probes use a separate search so the usual top-down
 * allocator does not pay for tracking the largest run. */
static uint32_t __attribute__((noinline))
find_lowest_run(uint32_t count, uint32_t low, uint32_t high, uint32_t stride)
{
    if (failed_range.high == high && failed_range.low == low &&
        failed_range.stride == stride && count > failed_range.longest) {
        return 0;
    }
    uint32_t length = 0;
    uint32_t longest = 0;
    for (uint32_t page = low; page < high; page++) {
        if (run_lengths[page]) {
            if (length > longest) {
                longest = length;
            }
            length = 0;
        } else if (length || !(page & (stride - 1))) {
            if (++length == count) {
                return page + 1 - count;
            }
        }
    }
    failed_range.low = low;
    failed_range.high = high;
    failed_range.stride = stride;
    failed_range.longest = length > longest ? length : longest;
    return 0;
}

static uint32_t find_best_fit_run(uint32_t count, uint32_t low, uint32_t high,
                                  uint32_t stride)
{
    uint32_t best = 0, best_length = UINT32_MAX;
    for (uint32_t end = high; end > low;) {
        uint32_t start = end;
        while (start > low && !run_lengths[start - 1]) {
            start--;
        }
        uint32_t length = end - start;
        if (length >= count && length < best_length) {
            uint32_t candidate = (end - count) & ~(stride - 1);
            if (candidate >= start) {
                best = candidate;
                best_length = length;
                if (length == count) {
                    break;
                }
            }
        }
        if (start == low) {
            break;
        }
        end = start - 1;
    }
    return best;
}

static void *alloc_between(uint32_t count, uint32_t lowest, uint32_t highest,
                           uint32_t alignment, bool bottom_up, bool physical, bool best_fit)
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
    bool retried = false;
again:
    if (initialized && high > low && count <= high - low &&
        count <= available_pages + held_pages) {
        uint32_t stride = alignment / MM_PAGE_SIZE;
        if (bottom_up || best_fit) {
            uint32_t start = best_fit ? find_best_fit_run(count, low, high, stride) :
                                        find_lowest_run(count, low, high, stride);
            if (start) {
                mark_run(start, count);
                result = (void *)(start * MM_PAGE_SIZE);
            }
        } else {
            uint32_t length = 0;
            for (uint32_t page = high; page > low;) {
                page--;
                if (run_lengths[page] ||
                    (!physical && remapped_image_address(page * MM_PAGE_SIZE))) {
                    length = 0;
                    continue;
                }
                length++;
                if (length >= count && !(page & (stride - 1))) {
                    mark_run(page, count);
                    result = (void *)(page * MM_PAGE_SIZE);
                    break;
                }
            }
        }
    }
    if (!result && !retried && release_held()) {
        retried = true;
        goto again;
    }
    cpu_irq_restore(flags);
    if (result) {
        zero_pages(physical ? (void *)(PHYSICAL_ALIAS + (uint32_t)result) : result, count);
    }
    return result;
}

void *mm_alloc_pages_between(uint32_t count, uint32_t lowest, uint32_t highest,
                             uint32_t alignment)
{
    return alloc_between(count, lowest, highest, alignment, false, false, false);
}

void *mm_alloc_physical_pages(uint32_t count, uint32_t lowest, uint32_t highest,
                              uint32_t alignment, bool bottom_up)
{
    return alloc_between(count, lowest, highest, alignment, bottom_up, true, false);
}

void *mm_alloc_physical_pages_packed(uint32_t count, uint32_t lowest,
                                     uint32_t highest, uint32_t alignment)
{
    return alloc_between(count, lowest, highest, alignment, false, true, true);
}

void *mm_alloc_kernel_pages(uint32_t count)
{
    void *pages = mm_alloc_pages(count);
    if (!pages && image_pages) {
        pages = mm_alloc_physical_pages(count, image_start,
                    image_start + image_pages * MM_PAGE_SIZE - 1, MM_PAGE_SIZE, true);
        if (pages) {
            return (void *)(PHYSICAL_ALIAS + (uint32_t)pages);
        }
    }
    return pages;
}

static void set_pte(uint32_t virt, uint32_t phys, uint32_t bits);
static uint32_t *pte_slot(uint32_t virt);

/* The loader owns the image VA while the title runs. Keep identity users
 * away from displaced VAs; DMA callers reach their frames through the alias. */
bool mm_map_low_image(uint32_t start, uint32_t count, uint32_t image_end)
{
    if (image_pages || !count) {
        return false;
    }
    void *backing = mm_alloc_pages_between(count, image_end, UINT32_MAX, MM_PAGE_SIZE);
    if (!backing) {
        return false;
    }
    image_start = start;
    image_pages = count;
    for (uint32_t off = 0; off < count * MM_PAGE_SIZE; off += MM_PAGE_SIZE) {
        uint32_t frame = (uint32_t)backing + off;
        run_lengths[frame / MM_PAGE_SIZE] = MOVABLE_PAGE;
        set_pte(start + off, frame, PTE_PRESENT | PTE_WRITE);
    }
    return true;
}

void mm_unmap_low_image(void)
{
    uint32_t irq_flags = cpu_irq_save();
    for (uint32_t off = 0; off < image_pages * MM_PAGE_SIZE; off += MM_PAGE_SIZE) {
        uint32_t phys = image_start + off;
        uint32_t backing = mm_lookup_physical(phys);
        uint32_t flags = *pte_slot(PHYSICAL_ALIAS + phys) & PAGE_MASK;
        set_pte(phys, phys, flags);
        if (backing) {
            release_private_backing(backing / MM_PAGE_SIZE);
        }
    }
    image_pages = 0;
    cpu_irq_restore(irq_flags);
}

/* After paging starts, a new page table can occupy a frame whose low
 * address belongs to the remapped title. Use the RAM alias to walk it.
 * Boot-time map_range still uses direct addresses before paging. */
static uint32_t *page_table(uint32_t pde)
{
    return (uint32_t *)(PHYSICAL_ALIAS + (pde & ~PAGE_MASK));
}

uint32_t mm_lookup_physical(uint32_t address)
{
    if (!initialized || (address >= total_ram && address - PHYSICAL_ALIAS >= total_ram &&
                         !mm_system_address(address) &&
                         !mm_reserve_address(address))) {
        return address;
    }
    uint32_t pde = directory[address >> 22];
    if (!(pde & PTE_PRESENT)) {
        return 0;
    }
    const uint32_t *table = page_table(pde);
    uint32_t pte = table[(address / MM_PAGE_SIZE) % TABLE_ENTRIES];
    /* Reserved system pages retain their frame with the present bit clear. */
    return pte && !(pte & PTE_ZERO) ? (pte & ~PAGE_MASK) | (address & PAGE_MASK) : 0;
}

void mm_pin_frame(uint32_t physical)
{
    uint32_t page = physical / MM_PAGE_SIZE;
    uint32_t flags = cpu_irq_save();
    if (page < end_page) {
        if (run_lengths[page] == MOVABLE_PAGE) {
            run_lengths[page] = 1;
        } else if (run_lengths[page] == DMA_PINNED_PAGE) {
            run_lengths[page] = DMA_EXPOSED_PAGE;
        }
    }
    cpu_irq_restore(flags);
}

uint32_t mm_pin_dma_address(uint32_t address, bool *pinned)
{
    uint32_t flags = cpu_irq_save();
    mm_resolve_zero(address);
    uint32_t physical = mm_lookup_physical(address);
    uint32_t page = physical / MM_PAGE_SIZE;
    *pinned = page < end_page && run_lengths[page] == MOVABLE_PAGE;
    if (*pinned) {
        run_lengths[page] = DMA_PINNED_PAGE;
    }
    cpu_irq_restore(flags);
    return physical;
}

void mm_unpin_dma_address(uint32_t physical)
{
    uint32_t flags = cpu_irq_save();
    uint32_t page = physical / MM_PAGE_SIZE;
    if (page < end_page) {
        if (run_lengths[page] == DMA_PINNED_PAGE) {
            run_lengths[page] = MOVABLE_PAGE;
        } else if (run_lengths[page] == DMA_EXPOSED_PAGE) {
            run_lengths[page] = 1;
        } else if (run_lengths[page] == DMA_RETIRED_PAGE) {
            release_run(page, 1);
        }
    }
    cpu_irq_restore(flags);
}

uint32_t mm_physical(uint32_t address)
{
    if (!mm_reserve_address(address) && !remapped_image_address(address)) {
        return mm_lookup_physical(address);
    }
    uint32_t flags = cpu_irq_save();
    mm_resolve_zero(address);
    uint32_t physical = mm_lookup_physical(address);
    mm_pin_frame(physical);
    cpu_irq_restore(flags);
    return physical;
}

static void set_pte(uint32_t virt, uint32_t phys, uint32_t bits)
{
    uint32_t *table = page_table(directory[virt >> 22]);
    table[(virt / MM_PAGE_SIZE) % TABLE_ENTRIES] = phys | bits;
    __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
}

static uint32_t *pte_slot(uint32_t virt)
{
    uint32_t pde = directory[virt >> 22];
    if (!(pde & PTE_PRESENT) || (pde & PDE_LARGE)) {
        return NULL;
    }
    return &page_table(pde)[(virt / MM_PAGE_SIZE) % TABLE_ENTRIES];
}

/* A nonpresent zero PTE holds the original protection in place of a
 * frame number. No shared writable zero page or physical alias escapes. */
uint16_t mm_zero_protection(uint32_t address)
{
    bool demand_paged = mm_reserve_address(address) || remapped_image_address(address);
    uint32_t *slot = initialized && demand_paged ? pte_slot(address) : NULL;
    return slot && (*slot & PTE_ZERO) ? *slot >> 12 : 0;
}

void mm_protect_zero(uint32_t address, uint16_t protect, bool present,
                     bool writable, bool uncached)
{
    set_pte(address & ~PAGE_MASK, (uint32_t)protect << 12,
            PTE_ZERO | (present ? PTE_READABLE : 0) | (writable ? PTE_WRITE : 0) |
            (uncached ? PTE_PCD | PTE_PWT : 0));
}

/* Before entering the title, discard private image pages initialized to
 * zero. Their first CPU access or physical-address query supplies a frame. */
uint32_t mm_defer_zero_image_pages(void)
{
    uint32_t freed = 0;
    uint32_t flags = cpu_irq_save();
    for (uint32_t i = 0; i < image_pages; i++) {
        uint32_t va = image_start + i * MM_PAGE_SIZE;
        const uint32_t *words = (const uint32_t *)va;
        unsigned word = 0;
        while (word < MM_PAGE_SIZE / sizeof(*words) && !words[word]) {
            word++;
        }
        if (word == MM_PAGE_SIZE / sizeof(*words)) {
            uint32_t backing = mm_lookup_physical(va);
            mm_protect_zero(va, 4, true, true, false);
            release_run(backing / MM_PAGE_SIZE, 1);
            freed++;
        }
    }
    cpu_irq_restore(flags);
    return freed;
}

/* Only private, cached pages with no exposed frame number are eligible.
 * Check every word before discarding. A clean PTE alone is insufficient
 * because the loader or a previous mapping could have written the frame. */
static uint32_t reclaim_zero_pages(uint32_t need)
{
    uint32_t freed = 0;
    for (uint32_t d = MM_RESERVE_BASE >> 22; d < MM_RESERVE_LIMIT >> 22; d++) {
        if (!(directory[d] & PTE_PRESENT)) {
            continue;
        }
        uint32_t *table = page_table(directory[d]);
        for (unsigned i = 0; i < TABLE_ENTRIES; i++) {
            uint32_t pte = table[i], frame = pte / MM_PAGE_SIZE;
            if ((pte & (PTE_PRESENT | PTE_WRITE | PTE_PCD | PTE_PWT)) !=
                (PTE_PRESENT | PTE_WRITE) || run_lengths[frame] != MOVABLE_PAGE ||
                !mm_page_protect[frame]) {
                continue;
            }
            const uint32_t *words = (const uint32_t *)(PHYSICAL_ALIAS + frame * MM_PAGE_SIZE);
            unsigned w = 0;
            while (w < MM_PAGE_SIZE / sizeof(*words) && !words[w]) {
                w++;
            }
            if (w != MM_PAGE_SIZE / sizeof(*words)) {
                continue;
            }
            mm_protect_zero((d << 22) + i * MM_PAGE_SIZE, mm_page_protect[frame],
                            true, true, false);
            mm_page_protect[frame] = 0;
            release_run(frame, 1);
            if (++freed == need) {
                return freed;
            }
        }
    }
    return freed;
}

static void *alloc_reserve_frame(bool prefer_identity)
{
    if (prefer_identity) {
        void *page = mm_alloc_pages(1);
        if (page) {
            return page;
        }
    }
    if (image_pages) {
        /* Use displaced frames from the bottom, leaving identity addresses
         * available for paging structures and the top of the DMA window for
         * bounded device allocations. */
        void *page = mm_alloc_physical_pages(1, image_start,
                            image_start + image_pages * MM_PAGE_SIZE - 1, MM_PAGE_SIZE, true);
        if (page) {
            return page;
        }
    }
    /* Keep movable anonymous backing away from the high, identity-mapped
     * kernel stacks and page tables. Interleaving them strands fixed pages
     * across the space needed for later contiguous device allocations. */
    return prefer_identity ? NULL :
           mm_alloc_physical_pages(1, 0, UINT32_MAX, MM_PAGE_SIZE, true);
}

bool mm_resolve_zero(uint32_t address)
{
    uint32_t flags = cpu_irq_save();
    uint16_t protect = mm_zero_protection(address);
    if (!protect) {
        cpu_irq_restore(flags);
        return false;
    }
    uint32_t pte = *pte_slot(address);
    bool image = remapped_image_address(address);
    /* A remapped image page can use displaced frames through the RAM alias,
     * even when no identity-mapped frames remain free. */
    uint32_t page = (uint32_t)alloc_reserve_frame(image) / MM_PAGE_SIZE;
    if (!page && reclaim_zero_pages(1)) {
        page = (uint32_t)alloc_reserve_frame(image) / MM_PAGE_SIZE;
    }
    if (page) {
        run_lengths[page] = MOVABLE_PAGE;
        if (!image) {
            mm_page_protect[page] = protect;
        }
        set_pte(address & ~PAGE_MASK, page * MM_PAGE_SIZE,
                (pte & (PTE_WRITE | PTE_PWT | PTE_PCD)) |
                ((pte & PTE_READABLE) ? PTE_PRESENT : 0));
    }
    cpu_irq_restore(flags);
    return page && (pte & PTE_READABLE);
}

static bool relocate_compact_pages(uint32_t base, uint32_t end, uint32_t first,
                                   uint32_t count, uint32_t *destination)
{
    uint32_t dest = *destination;
    for (uint32_t d = base >> 22; d <= (end - 1) >> 22; d++) {
        if (!(directory[d] & PTE_PRESENT)) {
            continue;
        }
        uint32_t *table = page_table(directory[d]);
        unsigned from_index = d == base >> 22 ? (base >> 12) % TABLE_ENTRIES : 0;
        unsigned until_index = d == (end - 1) >> 22 ?
                               ((end - 1) >> 12) % TABLE_ENTRIES + 1 : TABLE_ENTRIES;
        for (unsigned i = from_index; i < until_index; i++) {
            uint32_t pte = table[i], src = pte / MM_PAGE_SIZE;
            if ((pte & PTE_ZERO) || src - first >= count || run_lengths[src] != MOVABLE_PAGE) {
                continue;
            }
            do {
                if (dest == first_page) {
                    return false;
                }
                dest--;
            } while (dest - first < count || run_lengths[dest]);
            run_lengths[dest] = MOVABLE_PAGE;
            uint32_t *to = (uint32_t *)(PHYSICAL_ALIAS + dest * MM_PAGE_SIZE);
            const uint32_t *from = (const uint32_t *)(PHYSICAL_ALIAS + src * MM_PAGE_SIZE);
            for (unsigned w = 0; w < MM_PAGE_SIZE / sizeof(*to); w++) {
                to[w] = from[w];
            }
            mm_page_protect[dest] = mm_page_protect[src];
            mm_page_protect[src] = 0;
            run_lengths[src] = 0;
            set_pte((d << 22) + i * MM_PAGE_SIZE, dest * MM_PAGE_SIZE, pte & PAGE_MASK);
        }
    }
    *destination = dest;
    return true;
}

void *mm_compact_pages(uint32_t count, uint32_t lowest, uint32_t highest,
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
    uint32_t first = compact_target(run_lengths, low, high, count,
                                    alignment / MM_PAGE_SIZE);
    /* Reclaim only on a real shortage. Leave room for page faults and
     * kernel I/O during a burst of physical allocations. */
    if (first && count > available_pages) {
        reclaim_zero_pages(count - available_pages + 16);
    }
    if (!first || count > available_pages) {
        cpu_irq_restore(flags);
        return NULL;
    }

    /* The free count guarantees one outside destination per occupied
     * target page. Walk the image and populated reserve tables for reverse mappings.
     * No IRQ may expose a physical address between the scan and remap. */
    uint32_t dest = end_page;
    if ((image_pages && !relocate_compact_pages(image_start,
             image_start + image_pages * MM_PAGE_SIZE, first, count, &dest)) ||
        !relocate_compact_pages(MM_RESERVE_BASE, MM_RESERVE_LIMIT, first, count, &dest)) {
        cpu_irq_restore(flags);
        return NULL;
    }
    /* Never overwrite a live mapping if its ownership metadata disagrees. */
    for (uint32_t i = first; i < first + count; i++) {
        if (run_lengths[i]) {
            cpu_irq_restore(flags);
            return NULL;
        }
    }
    mark_run(first, count);
    cpu_irq_restore(flags);
    void *result = (void *)(first * MM_PAGE_SIZE);
    zero_pages((void *)(PHYSICAL_ALIAS + (uint32_t)result), count);
    return result;
}

void mm_set_page_access(uint32_t address, bool present, bool writable, bool uncached)
{
    uint32_t phys = mm_lookup_physical(address) & ~PAGE_MASK;
    uint32_t bits = (present ? PTE_PRESENT : 0) | (writable ? PTE_WRITE : 0) |
                    (uncached ? PTE_PCD | PTE_PWT : 0);
    if (mm_reserve_address(address)) {
        set_pte(address & ~PAGE_MASK, phys, bits);
        return;
    }
    if (!remapped_image_address(phys)) {
        set_pte(phys, phys, bits);
    }
    if (remapped_image_address(address)) {
        set_pte(address & ~PAGE_MASK, phys, bits);
    }
    if (phys < total_ram) {
        set_pte(PHYSICAL_ALIAS + phys, phys, bits);
    }
    if (mm_system_address(address)) {
        set_pte(address & ~PAGE_MASK, phys, bits);
    }
}

bool mm_probe_set_va(uint32_t virt, bool hide, uint32_t *frame)
{
    *frame = UINT32_MAX;
    if (!initialized) {
        return false;
    }
    uint32_t *pte = pte_slot(virt);
    if (!pte || !*pte || (*pte & PTE_ZERO)) {
        return false;
    }
    *frame = *pte / MM_PAGE_SIZE;
    if (hide == !(*pte & PTE_PRESENT)) {
        return false;
    }
    *pte ^= PTE_PRESENT;
    __asm__ volatile("invlpg (%0)" :: "r"(virt & ~PAGE_MASK) : "memory");
    return true;
}

bool mm_is_paging_frame(uint32_t frame)
{
    if (!initialized) {
        return true;
    }
    if ((uint32_t)directory / MM_PAGE_SIZE == frame) {
        return true;
    }
    for (unsigned i = 0; i < TABLE_ENTRIES; i++) {
        if ((directory[i] & (PTE_PRESENT | PDE_LARGE)) == PTE_PRESENT &&
            directory[i] / MM_PAGE_SIZE == frame) {
            return true;
        }
    }
    return false;
}

bool mm_firmware_frame(uint32_t frame)
{
    return frame < 0x10000u / MM_PAGE_SIZE ||
           (frame >= (uint32_t)__firmware_ram_start / MM_PAGE_SIZE &&
            frame < (uint32_t)__stack_top / MM_PAGE_SIZE);
}

void *mm_alloc_system_pages(uint32_t count)
{
    uint32_t flags = cpu_irq_save();
    if (count > available_pages) {
        release_held();
    }
    if (!count || count > available_pages) {
        cpu_irq_restore(flags);
        return NULL;
    }

    uint32_t end = 0, length = 0;
    while (end < total_ram / MM_PAGE_SIZE && length < count) {
        length = system_ptes[end++] ? 0 : length + 1;
    }
    if (length != count) {
        cpu_irq_restore(flags);
        return NULL;
    }

    uint32_t first = end - count;
    uint32_t phys = end_page;
    for (uint32_t i = first; i < end; i++) {
        do {
            phys--;
        } while (run_lengths[phys]);
        mark_run(phys, 1);
        system_ptes[i] = phys * MM_PAGE_SIZE | PTE_PRESENT | PTE_WRITE;
    }
    cpu_irq_restore(flags);
    void *address = (void *)(MM_SYSTEM_BASE + first * MM_PAGE_SIZE);
    zero_pages(address, count);
    return address;
}

void mm_free_system_pages(uint32_t address, uint32_t count)
{
    uint32_t flags = cpu_irq_save();
    for (uint32_t i = 0; i < count; i++, address += MM_PAGE_SIZE) {
        uint32_t phys = mm_physical(address);
        set_pte(address, 0, 0);
        mm_free_pages((void *)phys, 1);
    }
    cpu_irq_restore(flags);
}

int mm_free_pages(void *ptr, uint32_t count)
{
    uint32_t address = (uint32_t)ptr;
    if (address - PHYSICAL_ALIAS < total_ram) {
        address -= PHYSICAL_ALIAS;
    }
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
        failed_range.high = 0;
        result = 0;
    }

    cpu_irq_restore(flags);
    return result;
}

/* These page mappings are private to the Xbox virtual-memory services.
 * Physical frames remain individually owned so decommit can return any subset. */
bool mm_back_reserve_page(uint32_t address)
{
    uint32_t index = address >> 22;
    uint32_t *table = NULL;
    if (!(directory[index] & PTE_PRESENT)) {
        table = mm_alloc_kernel_pages(1);
        if (!table) {
            uint32_t flags = cpu_irq_save();
            uint32_t reclaimed = reclaim_zero_pages(32);
            cpu_irq_restore(flags);
            if (!reclaimed || !(table = mm_alloc_kernel_pages(1))) {
                return false;
            }
        }
    }

    void *page = alloc_reserve_frame(false);
    if (!page) {
        uint32_t flags = cpu_irq_save();
        uint32_t reclaimed = reclaim_zero_pages(32);
        cpu_irq_restore(flags);
        if (reclaimed) {
            page = alloc_reserve_frame(false);
        }
    }
    if (!page) {
        if (table) {
            mm_free_pages(table, 1);
        }
        return false;
    }
    uint32_t flags = cpu_irq_save();
    if (table) {
        directory[index] = mm_lookup_physical((uintptr_t)table) | PTE_PRESENT | PTE_WRITE;
    }
    set_pte(address, (uintptr_t)page, PTE_PRESENT | PTE_WRITE);
    run_lengths[(uintptr_t)page / MM_PAGE_SIZE] = MOVABLE_PAGE;
    cpu_irq_restore(flags);
    return true;
}

void mm_unback_reserve_page(uint32_t address)
{
    uint32_t index = address >> 22;
    uint32_t *table = page_table(directory[index]);
    uint32_t flags = cpu_irq_save();
    uint32_t phys = mm_lookup_physical(address);
    if (!phys && !mm_zero_protection(address)) {
        cpu_irq_restore(flags);
        return;
    }
    set_pte(address, 0, 0);
    if (phys) {
        release_private_backing(phys / MM_PAGE_SIZE);
    }
    cpu_irq_restore(flags);
    for (unsigned i = 0; i < TABLE_ENTRIES; i++) {
        if (table[i]) {
            return;
        }
    }
    directory[index] = 0;
    mm_free_pages(table, 1);
}

/* Accepts a RAM address given directly or through the alias, and checks
 * the mapping the caller will use. */
static bool ram_range_access(uint32_t address, uint32_t size, uint32_t mask)
{
    uint32_t limit = end_page * MM_PAGE_SIZE;
    if (!initialized || !size) {
        return false;
    }
    if (mm_reserve_address(address)) {
        if (size > MM_RESERVE_LIMIT - address) {
            return false;
        }
    } else if (mm_system_address(address)) {
        uint32_t offset = address - MM_SYSTEM_BASE;
        if (offset >= total_ram || size > total_ram - offset) {
            return false;
        }
    } else {
        uint32_t offset = address >= PHYSICAL_ALIAS ? address - PHYSICAL_ALIAS : address;
        if (offset < MM_PAGE_SIZE || offset >= limit || size > limit - offset) {
            return false;
        }
    }
    uint32_t first = address / MM_PAGE_SIZE;
    uint32_t last = (address + size - 1) / MM_PAGE_SIZE;
    for (uint32_t page = first; page <= last; page++) {
        uint32_t pde = directory[page / TABLE_ENTRIES];
        if (!(pde & PTE_PRESENT)) {
            return false;
        }
        const uint32_t *table = page_table(pde);
        if (table[page % TABLE_ENTRIES] & PTE_ZERO) {
            mm_resolve_zero(page * MM_PAGE_SIZE);
        }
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

int mm_free_pages_later(void *ptr, uint32_t count)
{
    uint32_t address = (uint32_t)ptr;
    if (address - PHYSICAL_ALIAS < total_ram) {
        address -= PHYSICAL_ALIAS;
    }
    uint32_t first = address / MM_PAGE_SIZE;
    uint32_t flags = cpu_irq_save();
    int result = -1;

    if (initialized && (address & PAGE_MASK) == 0 &&
        first >= first_page && first < end_page &&
        count > 0 && count <= end_page - first && run_lengths[first] == count) {
        if (count > HELD_PAGES_MAX) {
            release_run(first, count);
        } else {
            while (held_runs == HELD_RUNS || held_pages + count > HELD_PAGES_MAX) {
                release_oldest_held();
            }
            held[held_runs].first = first;
            held[held_runs].count = count;
            held_runs++;
            held_pages += count;
        }
        result = 0;
    }

    cpu_irq_restore(flags);
    return result;
}

uint32_t mm_largest_free_run(void)
{
    uint32_t flags = cpu_irq_save();
    uint32_t longest = 0, length = 0;
    for (uint32_t i = first_page; i < end_page; i++) {
        length = run_lengths[i] ? 0 : length + 1;
        if (length > longest) {
            longest = length;
        }
    }
    cpu_irq_restore(flags);
    return longest;
}

uint32_t mm_free_page_count(void)
{
    uint32_t flags = cpu_irq_save();
    uint32_t count = available_pages + held_pages;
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



uint32_t mm_ram_bytes(void)
{
    return total_ram;
}
