/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Kernel heap: power-of-two size classes in slab pages, plus whole page
 * runs for large blocks. Original code (a standard segregated free-list
 * design).
 *
 * Every page the heap owns starts with a 16-byte header, so kfree() finds
 * the header by rounding the pointer down to its page:
 *   slab page:  header, then equal blocks of the page's size class;
 *               free blocks are linked through their first word
 *   large run:  header (with the run length), then the caller's block
 * A block is never at offset 0 of its page, so the header is always
 * readable from the block's address.
 */
#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "cpu.h"
#include "kheap.h"
#include "mm.h"

void *memset(void *dst, int c, size_t n);

#define HEADER_SIZE   16u
#define SLAB_MAGIC    0x42414C53u   /* "SLAB" */
#define LARGE_MAGIC   0x4752414Cu   /* "LARG" */
#define FREE_POISON   0xDEADF4EEu
#define CLASS_MIN_SHIFT 4u          /* 16 bytes */
#define CLASS_COUNT   8u            /* 16 .. 2048 */

struct page_header {
    uint32_t magic;
    uint32_t value;     /* slab: block size; large: page count */
    uint32_t in_use;    /* slab: live blocks in this page */
    uint32_t reserved;
};

struct free_block {
    struct free_block *next;
    uint32_t poison;
};

static struct free_block *free_lists[CLASS_COUNT];
static struct kheap_stats stats;

static unsigned size_class(size_t size)
{
    unsigned cls = 0;
    size_t block = 1u << CLASS_MIN_SHIFT;
    while (block < size) {
        block <<= 1;
        cls++;
    }
    return cls;
}

/* Carve a new slab page into blocks of one class. IRQs disabled. */
static int grow_class(unsigned cls)
{
    struct page_header *page = mm_alloc_kernel_pages(1);
    if (!page) {
        return -1;
    }
    uint32_t block = 1u << (cls + CLASS_MIN_SHIFT);
    page->magic = SLAB_MAGIC;
    page->value = block;
    page->in_use = 0;

    /* Blocks follow the 16-byte header, so every block is 16-byte aligned. */
    for (uint32_t off = HEADER_SIZE; off + block <= MM_PAGE_SIZE;
         off += block) {
        struct free_block *b = (struct free_block *)((uint8_t *)page + off);
        b->next = free_lists[cls];
        b->poison = FREE_POISON;
        free_lists[cls] = b;
    }
    stats.slab_pages++;
    return 0;
}

void *kmalloc(size_t size)
{
    if (size == 0) {
        size = 1;
    }

    if (size > KHEAP_SMALL_MAX) {
        if (size > (size_t)128u << 20) {
            return NULL;
        }
        uint32_t pages = (uint32_t)((size + HEADER_SIZE + MM_PAGE_SIZE - 1) /
                                    MM_PAGE_SIZE);
        struct page_header *run = mm_alloc_kernel_pages(pages);
        if (!run) {
            return NULL;
        }
        run->magic = LARGE_MAGIC;
        run->value = pages;
        uint32_t flags = cpu_irq_save();
        stats.large_runs++;
        cpu_irq_restore(flags);
        return (uint8_t *)run + HEADER_SIZE;
    }

    unsigned cls = size_class(size);
    uint32_t flags = cpu_irq_save();
    if (!free_lists[cls] && grow_class(cls) != 0) {
        cpu_irq_restore(flags);
        return NULL;
    }
    struct free_block *b = free_lists[cls];
    free_lists[cls] = b->next;
    struct page_header *page =
        (struct page_header *)((uint32_t)b & ~(MM_PAGE_SIZE - 1));
    page->in_use++;
    stats.small_in_use++;
    cpu_irq_restore(flags);
    b->poison = 0;
    return b;
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p) {
        memset(p, 0, size ? size : 1);
    }
    return p;
}

void kfree(void *ptr)
{
    if (!ptr) {
        return;
    }
    uint32_t addr = (uint32_t)ptr;
    struct page_header *page =
        (struct page_header *)(addr & ~(MM_PAGE_SIZE - 1));

    if (page->magic == LARGE_MAGIC && addr == (uint32_t)page + HEADER_SIZE) {
        uint32_t pages = page->value;
        page->magic = 0;
        uint32_t flags = cpu_irq_save();
        stats.large_runs--;
        cpu_irq_restore(flags);
        mm_free_pages(page, pages);
        return;
    }

    if (page->magic != SLAB_MAGIC) {
        kprintf("kheap: kfree(%08x) is not a heap block\n", addr);
        return;
    }
    uint32_t block = page->value;
    struct free_block *b = ptr;
    if (addr - (uint32_t)page < HEADER_SIZE ||
        (addr - (uint32_t)page - HEADER_SIZE) % block != 0) {
        kprintf("kheap: kfree(%08x) is not the start of a block\n", addr);
        return;
    }
    if (b->poison == FREE_POISON) {
        kprintf("kheap: kfree(%08x) looks like a double free\n", addr);
        return;
    }

    unsigned cls = size_class(block);
    uint32_t flags = cpu_irq_save();
    b->poison = FREE_POISON;
    b->next = free_lists[cls];
    free_lists[cls] = b;
    page->in_use--;
    stats.small_in_use--;
    cpu_irq_restore(flags);
}

#define TRIM_MAGIC 0x4D495254u   /* "TRIM" */

uint32_t kheap_trim(void)
{
    uint32_t flags = cpu_irq_save();
    struct page_header *empty = NULL;
    /* Mark every slab page with no live blocks, chaining them through
     * their (no longer needed) block-size field. */
    for (unsigned cls = 0; cls < CLASS_COUNT; cls++) {
        for (struct free_block *b = free_lists[cls]; b; b = b->next) {
            struct page_header *page =
                (struct page_header *)((uint32_t)b & ~(MM_PAGE_SIZE - 1));
            if (page->magic == SLAB_MAGIC && page->in_use == 0) {
                page->magic = TRIM_MAGIC;
                page->value = (uint32_t)empty;
                empty = page;
            }
        }
        /* Drop the marked pages' blocks from the list. */
        struct free_block **link = &free_lists[cls];
        while (*link) {
            struct page_header *page =
                (struct page_header *)((uint32_t)*link & ~(MM_PAGE_SIZE - 1));
            if (page->magic == TRIM_MAGIC) {
                *link = (*link)->next;
            } else {
                link = &(*link)->next;
            }
        }
    }
    uint32_t freed = 0;
    while (empty) {
        struct page_header *next = (struct page_header *)empty->value;
        empty->magic = 0;
        mm_free_pages(empty, 1);
        stats.slab_pages--;
        freed++;
        empty = next;
    }
    cpu_irq_restore(flags);
    return freed;
}

void kheap_stats(struct kheap_stats *out)
{
    uint32_t flags = cpu_irq_save();
    *out = stats;
    cpu_irq_restore(flags);
}
