/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_KHEAP_H
#define FW_KHEAP_H

#include <stddef.h>
#include <stdint.h>

/* Kernel heap on top of the page allocator. Requires mm_init().
 *
 * Blocks up to KHEAP_SMALL_MAX bytes come from per-size slab pages
 * (sizes 16, 32, ... 2048); larger blocks get their own page run.
 * All blocks are 16-byte aligned. Safe to call from any task; not from
 * interrupt handlers. kfree(NULL) does nothing. */
#define KHEAP_SMALL_MAX 2048u

void *kmalloc(size_t size);
void *kzalloc(size_t size);
void kfree(void *ptr);

struct kheap_stats {
    uint32_t slab_pages;        /* pages holding small blocks */
    uint32_t large_runs;        /* live large allocations */
    uint32_t small_in_use;      /* live small blocks */
};
void kheap_stats(struct kheap_stats *out);

#endif
