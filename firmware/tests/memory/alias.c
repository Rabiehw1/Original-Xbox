/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Boot a dedicated test BIOS. Leave free frames only under a remapped
 * image, as seen when Shenmue II commits its 5 MiB buffer. */
#include "console.h"
#include "cpu.h"
#include "mm.h"
#include "xbe-tls.h"

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

static unsigned test_alias(void)
{
    const uint32_t image = 0x100000;
    const uint32_t pages = 16;
    CHECK(mm_map_low_image(image, pages, image + pages * MM_PAGE_SIZE));
    for (unsigned i = 0; i < pages; i++) {
        *(volatile uint32_t *)(image + i * MM_PAGE_SIZE) = 0xfeed0000 + i;
    }
    /* This boot ends after the test. Consume all identity runs. */
    for (unsigned count = 1024; count; count >>= 1) {
        while (mm_alloc_pages(count)) {
        }
    }
    CHECK(mm_free_page_count() == pages);

    /* Two page tables, one with a second entry that must survive decommit. */
    uint32_t base = MM_RESERVE_BASE + (4u << 20) - MM_PAGE_SIZE;
    for (unsigned i = 0; i < 3; i++) {
        uint32_t va = base + i * MM_PAGE_SIZE;
        CHECK(mm_back_reserve_page(va));
        CHECK(mm_ram_range_writable(va, MM_PAGE_SIZE));
        uint32_t pa = mm_lookup_physical(va);
        CHECK(pa >= image && pa < image + pages * MM_PAGE_SIZE);
        *(volatile uint32_t *)va = i + 1;
        CHECK(*(volatile uint32_t *)(MM_RAM_ALIAS + pa) == i + 1);
    }
    CHECK(mm_free_page_count() == pages - 5);
    mm_unback_reserve_page(base + MM_PAGE_SIZE);
    CHECK(mm_free_page_count() == pages - 4);
    CHECK(*(volatile uint32_t *)(base + 2 * MM_PAGE_SIZE) == 3);
    mm_unback_reserve_page(base + 2 * MM_PAGE_SIZE);
    mm_unback_reserve_page(base);
    CHECK(!mm_lookup_physical(base) && mm_free_page_count() == pages);

    struct xbe_tls thread = {0};
    uint32_t stack[16];
    CHECK(xbe_tls_prepare(&thread, image, pages * MM_PAGE_SIZE, 0,
                          stack, stack + 16, 1, 20) == XBE_OK);
    CHECK((uintptr_t)thread.allocation >= MM_RAM_ALIAS);
    CHECK(xbe_tls_pcr(thread.selector)->prcb_data.current_thread == &thread.object);
    xbe_tls_release(&thread);
    CHECK(mm_free_page_count() == pages);
    for (unsigned i = 0; i < pages; i++) {
        CHECK(*(volatile uint32_t *)(image + i * MM_PAGE_SIZE) == 0xfeed0000 + i);
    }
    return 0;
}

int __real_mm_init(uint32_t bytes, uint32_t reserved);

int __wrap_mm_init(uint32_t bytes, uint32_t reserved)
{
    if (__real_mm_init(bytes, reserved)) {
        return -1;
    }
    unsigned line = test_alias();
    if (line) {
        kprintf("ALIAS-TEST failed at line %u\n", line);
    } else {
        kprintf("ALIAS-TEST passed\n");
    }
    cpu_cli();
    for (;;) {
        cpu_hlt();
    }
}
