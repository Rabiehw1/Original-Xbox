/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_MM_H
#define FW_MM_H

#include <stdint.h>

#define MM_PAGE_SIZE 4096u

/* Enable supervisor-only identity paging and initialize the page allocator.
 * Reserve the first MiB (including the standard XBE window), the linker
 * firmware storage range, and reserved_top_bytes at the top of RAM.
 * Both byte counts must be page-aligned. Returns 0 on success. */
int mm_init(uint32_t ram_bytes, uint32_t reserved_top_bytes);

/* Allocate zeroed, physically contiguous pages, or return NULL. Returned
 * addresses are page-aligned and are also the physical addresses. */
void *mm_alloc_pages(uint32_t count);

/* Allocate a zeroed run at a specific identity-mapped physical address.
 * Fails if any of the requested pages are reserved or already in use. */
void *mm_alloc_pages_at(uint32_t address, uint32_t count);

/* Release the exact run returned by mm_alloc_pages. Returns 0 on success. */
int mm_free_pages(void *ptr, uint32_t count);

uint32_t mm_free_page_count(void);

/* Exercise the allocator after paging is enabled. Run before scheduling. */
int mm_self_test(void);

#endif
