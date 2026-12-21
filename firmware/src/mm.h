/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_MM_H
#define FW_MM_H

#include <stdbool.h>
#include <stdint.h>

#define MM_PAGE_SIZE 4096u
/* Internal tables accessed directly from firmware, outside the exported PE. */
#define FW_PRIVATE_BSS __attribute__((section(".firmware_private")))
#define MM_MAX_RAM_BYTES (128u << 20)

/* Enable supervisor paging and initialize the page allocator.
 * Reserve the first MiB (including the standard XBE window), the linker
 * firmware storage range, and reserved_top_bytes at the top of RAM.
 * Both byte counts must be page-aligned. Returns 0 on success. */
int mm_init(uint32_t ram_bytes, uint32_t reserved_top_bytes);
/* Change the device reservation without displacing live pages. */
bool mm_resize_top_reserve(uint32_t bytes);

/* Allocate zeroed, physically contiguous pages, or return NULL. Returned
 * addresses are page-aligned and are also the physical addresses. */
uint32_t mm_low_ram_limit(void);
void *mm_alloc_pages(uint32_t count);

/* Allocate a kernel buffer or stack, using the RAM alias if necessary. */
void *mm_alloc_kernel_pages(uint32_t count);

/* Allocate a zeroed run at a specific identity-mapped physical address.
 * Fails if any of the requested pages are reserved or already in use. */
void *mm_alloc_pages_at(uint32_t address, uint32_t count);

/* Allocate an aligned run wholly inside the inclusive physical bounds. */
void *mm_alloc_pages_between(uint32_t count, uint32_t lowest, uint32_t highest,
                             uint32_t alignment);
/* Allocate a physical run. Use the RAM alias to access its contents. */
void *mm_alloc_physical_pages(uint32_t count, uint32_t lowest, uint32_t highest,
                              uint32_t alignment, bool bottom_up);

/* Keep large free runs available by using a smaller fitting physical range. */
void *mm_alloc_physical_pages_packed(uint32_t count, uint32_t lowest,
                                     uint32_t highest, uint32_t alignment);

bool mm_map_low_image(uint32_t start, uint32_t count, uint32_t image_end);
void mm_unmap_low_image(void);
uint32_t mm_defer_zero_image_pages(void);

/* Last resort for contiguous allocations. Move only private, unpinned
 * reservation backing and carry its per-frame protection information. */
void *mm_compact_pages(uint32_t count, uint32_t lowest, uint32_t highest,
                       uint32_t alignment);

/* Physical alias for title and allocated RAM (xboxdevwiki memory map).
 * Titles turn GPU addresses into pointers by adding this base. */
#define MM_RAM_ALIAS 0x80000000u
/* Separate kernel VA window. Consecutive system pages may map disjoint RAM. */
#define MM_SYSTEM_BASE 0xd0000000u
static inline bool mm_system_address(uint32_t address)
{
    return address - MM_SYSTEM_BASE < MM_MAX_RAM_BYTES;
}

/* RAM size given to mm_init. */
uint32_t mm_ram_bytes(void);

/* Start directly above the active identity-mapped RAM window. Leaving
 * a hole here inflates page indices in guest address-indexed tables. */
#define MM_RESERVE_BASE  (mm_ram_bytes())
#define MM_RESERVE_LIMIT 0x80000000u
static inline bool mm_reserve_address(uint32_t address)
{
    return address - MM_RESERVE_BASE < MM_RESERVE_LIMIT - MM_RESERVE_BASE;
}

/* Unexposed zero-filled pages can be reconstructed under pressure. */
uint16_t mm_zero_protection(uint32_t address);
bool mm_resolve_zero(uint32_t address);
void mm_protect_zero(uint32_t address, uint16_t protect, bool present,
                     bool writable, bool uncached);
extern uint16_t mm_page_protect[MM_MAX_RAM_BYTES / MM_PAGE_SIZE];

bool mm_back_reserve_page(uint32_t address);
void mm_unback_reserve_page(uint32_t address);

void *mm_alloc_system_pages(uint32_t count);
void mm_free_system_pages(uint32_t address, uint32_t count);

/* Internal lookup for the virtual memory manager with preemption disabled.
 * Use mm_physical for any address that can escape to a device or caller. */
uint32_t mm_lookup_physical(uint32_t address);
void mm_pin_frame(uint32_t physical);
/* Translate and pin reservation backing until decommit. */
uint32_t mm_physical(uint32_t address);
/* A synchronous DMA operation releases temporary pins on completion. */
uint32_t mm_pin_dma_address(uint32_t address, bool *pinned);
void mm_unpin_dma_address(uint32_t physical);

/* Change permissions for a page inside an owned RAM run, given by its
 * physical or alias address. Both mappings of the page change. */
void mm_set_page_access(uint32_t address, bool present, bool writable,
                        bool uncached);

/* Release the exact run returned by mm_alloc_pages. Returns 0 on success. */
int mm_free_pages(void *ptr, uint32_t count);
/* Frees pages after a delay: they stay unused until newer pages are held
 * past the limit or an allocation needs them. */
int mm_free_pages_later(void *ptr, uint32_t count);
/* The longest run of free pages (held pages count as used). */
uint32_t mm_largest_free_run(void);

/* Diagnostics (wait probe). Clear (hide) or set the present bit of the
 * page-table entry for virt. *frame gets the entry's physical page, or
 * UINT32_MAX if there is none. True if the entry changed. */
bool mm_probe_set_va(uint32_t virt, bool hide, uint32_t *frame);
/* True for the page directory and page tables. */
bool mm_is_paging_frame(uint32_t frame);
/* True for the low 64 KiB and the firmware's own image, data and stack. */
bool mm_firmware_frame(uint32_t frame);

uint32_t mm_free_page_count(void);

/* Check that every page in a RAM range, given directly or through the
 * alias, is present (or writable). */
bool mm_ram_range_present(uint32_t address, uint32_t size);
bool mm_ram_range_writable(uint32_t address, uint32_t size);
/* Size of the available run starting at a page-aligned allocator address. */
uint32_t mm_free_bytes_at(uint32_t address);

#endif
