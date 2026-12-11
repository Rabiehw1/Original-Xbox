/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Minimal fixed-base XBE loader. Layout and build-type address encodings
 * from https://xboxdevwiki.net/XBE; kernel ordinals from its Kernel page.
 * The title executes in the shared supervisor address space.
 */
#include "xbox-kernel-table.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "mm.h"
#include "xbe.h"
#include "wait-probe.h"
#include "xbox-calltrace.h"
#include "xbox-kernel.h"
#include "xbe-tls.h"
#include "xbox-thread.h"
#include "xbox-exports.h"

#define XBE_MAGIC               0x48454258u
#define XBE_MIN_HEADER          0x178u
#define XBE_SECTION_SIZE        0x38u
#define XBE_SECTION_EXECUTABLE  0x04u
#define XBE_RETAIL_ENTRY        0xA8FC57ABu
#define XBE_RETAIL_THUNK        0x5B6D40B6u
#define XBE_DEBUG_ENTRY         0x94859D4Bu
#define XBE_DEBUG_THUNK         0xEFB1F152u
#define XBE_MAX_SECTIONS        256u
#define XBE_MAX_IMPORTS         366u
#define XBE_STANDARD_BASE       0x00010000u
#define XBE_STACK_OVERHEAD     (2u * MM_PAGE_SIZE)
#define XBE_HOME_BASE           0x01000000u
#define XBE_HOME_CAPACITY       (4u << 20)

struct xbe_section {
    uint32_t flags;
    uint32_t address;
    uint32_t size;
    uint32_t file_offset;
    uint32_t file_size;
};

void *memset(void *dst, int c, size_t n);

extern uint8_t __firmware_ram_start[];

static enum xbe_result read_error(enum xbe_read_result status)
{
    return status == XBE_READ_CORRUPT ? XBE_CORRUPT : XBE_IO;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool fits(uint32_t offset, uint32_t size, uint32_t extent)
{
    return offset <= extent && size <= extent - offset;
}

static bool overlaps(uint32_t start, uint32_t size, uint32_t other,
                     uint32_t other_size)
{
    return size && other_size && (uint64_t)start < (uint64_t)other + other_size &&
           (uint64_t)other < (uint64_t)start + size;
}

static uint32_t resolve_import(uint32_t ordinal)
{
    return ordinal & 0x80000000u ? xbox_export_address(ordinal & 0x7fffffffu) : 0;
}

static enum xbe_result bind_imports(const struct xbe_section *section,
                                    uint32_t table_address, uint32_t entry)
{
    uint32_t *table = (uint32_t *)(uintptr_t)table_address;
    uint32_t available =
        (section->file_size - (table_address - section->address)) /
        sizeof(*table);

    /* A zero terminator must be present in the file-backed part of the
     * table. Ordinals the firmware does not implement yet are bound to
     * fallbacks (xbox-kernel-fallback.c) and listed here; only ordinals
     * no kernel exports stop the load. */
    uint32_t count = 0;
    unsigned missing = 0;
    unsigned fallbacks = 0;
    while (count < available && table[count] != 0) {
        if (count == XBE_MAX_IMPORTS) {
            kprintf("  XBE: kernel import table exceeds %u entries\n",
                    XBE_MAX_IMPORTS);
            return XBE_IMPORT;
        }
        if (!(table[count] & 0x80000000u)) {
            kprintf("  XBE: malformed import thunk %08x\n", table[count]);
            return XBE_IMPORT;
        }
        uint32_t ordinal = table[count] & 0x7fffffffu;
        if (!resolve_import(table[count])) {
            const struct xbox_kernel_export_info *info =
                xbox_kernel_export_info(ordinal);
            if (info && xbox_kernel_fallback_address(ordinal)) {
                kprintf("  XBE: not implemented yet, using a fallback: "
                        "#%u %s%s\n", ordinal, info->name,
                        info->kind == XBOX_KERNEL_DATA ? " (data, zeroed)" : "");
                fallbacks++;
            } else {
                kprintf("  XBE: unknown kernel ordinal %u\n", ordinal);
                missing++;
            }
        }
        count++;
    }
    if (count == available ||
        overlaps(table_address, (count + 1) * sizeof(*table), entry, 1)) {
        return XBE_IMPORT;
    }
    if (missing) {
        kprintf("  XBE: %u unknown kernel imports\n", missing);
        return XBE_IMPORT;
    }
    if (fallbacks) {
        kprintf("  XBE: %u of %u kernel imports use fallbacks\n",
                fallbacks, count);
    }
    xbox_trace_reset();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t ordinal = table[i] & 0x7fffffffu;
        uint32_t address = resolve_import(table[i]);
        if (!address) {
            address = xbox_kernel_fallback_address(ordinal);
        }
        table[i] = xbox_trace_wrap(ordinal, address);
    }
    return XBE_OK;
}

static enum xbe_result load_sections(const struct xbe_source *file,
                                    uint8_t *image, uint32_t base,
                                    uint32_t headers_size, uint32_t image_size,
                                    uint32_t table_offset, uint32_t count,
                                    uint32_t entry, uint32_t thunk,
                                    uint32_t tls, uint8_t *loaded)
{
    bool standard = base == XBE_STANDARD_BASE;
    struct xbe_section sections[XBE_MAX_SECTIONS];
    const struct xbe_section *imports = NULL;
    bool entry_found = false;

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *header = image + table_offset + i * XBE_SECTION_SIZE;
        struct xbe_section *section = &sections[i];
        *section = (struct xbe_section){
            le32(header), le32(header + 4), le32(header + 8),
            le32(header + 12), le32(header + 16),
        };
        if (section->address < base || section->address - base < headers_size ||
            !section->size ||
            !fits(section->address - base, section->size, image_size) ||
            !fits(section->file_offset, section->file_size, file->size) ||
            (section->file_size && section->file_offset < headers_size)) {
            return XBE_FORMAT;
        }

        /* A standard section's file extent can include alignment padding.
         * Do not map padding beyond the section's virtual extent. */
        if (section->file_size > section->size) {
            uint32_t aligned_size = (section->size + MM_PAGE_SIZE - 1) &
                                    ~(MM_PAGE_SIZE - 1);
            if (!standard || section->file_size > aligned_size) {
                return XBE_FORMAT;
            }
            section->file_size = section->size;
        }
        for (uint32_t j = 0; j < i; j++) {
            const struct xbe_section *other = &sections[j];
            if (overlaps(section->address, section->size,
                         other->address, other->size)) {
                return XBE_FORMAT;
            }
        }

        bool executable = (section->flags & XBE_SECTION_EXECUTABLE) != 0;
        if (i == 0) {
            xbox_title_code_reset();
            wait_probe_title_reset();
        }
        if (executable) {
            xbox_title_code_add(section->address, section->size);
        } else {
            wait_probe_add_data(section->address, section->size);
        }
        if (executable && entry >= section->address &&
            entry - section->address < section->file_size) {
            entry_found = true;
        }
        if ((standard || !executable) && thunk != 0 &&
            thunk % sizeof(uint32_t) == 0 && thunk >= section->address &&
            fits(thunk - section->address, sizeof(uint32_t), section->file_size)) {
            imports = section;
        }
    }

    if (!entry_found) {
        return XBE_FORMAT;
    }
    if (thunk && !imports) {
        return XBE_IMPORT;
    }

    /* Sections without the preload flag are loaded on demand with
     * XeLoadSection, except those the loader itself needs: the one with
     * the entry point, the import thunks and the TLS directory. */
    for (uint32_t i = 0; i < count; i++) {
        const struct xbe_section *section = &sections[i];
        bool needed = xbox_section_is_loaded_at_start(section->flags) ||
                      section == imports ||
                      (entry - section->address < section->size) ||
                      (tls && overlaps(tls, 24, section->address, section->size));
        loaded[i] = needed;
        if (!needed || !section->file_size) {
            continue;
        }
        enum xbe_read_result status = file->read(file->context, section->file_offset,
                               (void *)(uintptr_t)section->address,
                               section->file_size);
        if (status != XBE_READ_OK) {
            return read_error(status);
        }
    }
    if (tls) {
        if (tls < base || !fits(tls - base, 24, image_size)) {
            return XBE_FORMAT;
        }
        const uint8_t *directory = image + (tls - base);
        uint32_t start = le32(directory), end = le32(directory + 4);
        uint32_t index = le32(directory + 8), callbacks = le32(directory + 12);
        if (end < start) {
            return XBE_FORMAT;
        }
        for (uint32_t i = 0; i < count; i++) {
            const struct xbe_section *section = &sections[i];
            if (loaded[i] ||
                !((end > start && overlaps(start, end - start, section->address,
                                           section->size)) ||
                  overlaps(index, 4, section->address, section->size) ||
                  (callbacks && overlaps(callbacks, 4, section->address,
                                         section->size)))) {
                continue;
            }
            if (section->file_size) {
                enum xbe_read_result status = file->read(file->context,
                    section->file_offset, (void *)(uintptr_t)section->address,
                    section->file_size);
                if (status != XBE_READ_OK) {
                    return read_error(status);
                }
            }
            loaded[i] = true;
        }
    }
    return imports ? bind_imports(imports, thunk, entry) : XBE_OK;
}

static uint8_t section_loaded[XBE_MAX_SECTIONS];

enum xbe_result xbe_launch(const struct xbe_source *file, uint32_t *exit_code)
{
    uint8_t header[XBE_MIN_HEADER];

    if (!file || !file->read || !exit_code || file->size < sizeof(header)) {
        return XBE_FORMAT;
    }
    enum xbe_read_result status = file->read(file->context, 0, header, sizeof(header));
    if (status != XBE_READ_OK) {
        return read_error(status);
    }

    uint32_t base = le32(header + 0x104);
    uint32_t headers_size = le32(header + 0x108);
    uint32_t image_size = le32(header + 0x10c);
    uint32_t fixed_header_size = le32(header + 0x110);
    uint32_t count = le32(header + 0x11c);
    uint32_t section_table = le32(header + 0x120);
    if (le32(header) != XBE_MAGIC || fixed_header_size < XBE_MIN_HEADER ||
        fixed_header_size > headers_size || headers_size > file->size ||
        headers_size > image_size || !count || count > XBE_MAX_SECTIONS ||
        section_table < base || section_table - base < fixed_header_size ||
        !fits(section_table - base, count * XBE_SECTION_SIZE, headers_size)) {
        return XBE_FORMAT;
    }

    bool standard = base == XBE_STANDARD_BASE;
    uint32_t stack_reserve = le32(header + 0x130);
    uint32_t tls = le32(header + 0x12c);
    uint32_t other_imports = le32(header + 0x15c);
    kprintf("  XBE: base=%08x image=%u stack=%u sections=%u\n",
            base, image_size, stack_reserve, count);
    uint32_t capacity = standard ? (uintptr_t)__firmware_ram_start - base :
                                  XBE_HOME_CAPACITY;
    if (!standard && base != XBE_HOME_BASE) {
        kprintf("  XBE: unsupported load address %08x\n", base);
        return XBE_UNSUPPORTED;
    }
    if (image_size > capacity) {
        kprintf("  XBE: image needs %u bytes, fixed range allows %u\n",
                image_size, capacity);
        return XBE_UNSUPPORTED;
    }
    bool unsupported = false;
    if (tls) {
        kprintf("  XBE: TLS directory at %08x\n", tls);
    }
    if (other_imports) {
        kprintf("  XBE: non-kernel imports required at %08x\n", other_imports);
        unsupported = true;
    }

    uint32_t encoded_entry = le32(header + 0x128);
    uint32_t encoded_thunk = le32(header + 0x158);
    uint32_t entry = encoded_entry ^ XBE_RETAIL_ENTRY;
    uint32_t thunk_key = XBE_RETAIL_THUNK;
    /* The two decoded entry addresses cannot both fall in either arena.
     * Decode the thunk with the same variant and validate both in sections. */
    if (standard && (entry < base || !fits(entry - base, 1, image_size))) {
        entry = encoded_entry ^ XBE_DEBUG_ENTRY;
        thunk_key = XBE_DEBUG_THUNK;
    }
    if (entry < base || !fits(entry - base, 1, image_size)) {
        return XBE_FORMAT;
    }
    uint32_t thunk = encoded_thunk ? encoded_thunk ^ thunk_key : 0;

    uint32_t image_end = (base + image_size + MM_PAGE_SIZE - 1) & ~(MM_PAGE_SIZE - 1);
    uint32_t reserve_start = standard ? mm_low_ram_limit() : base;
    const uint32_t dma_limit = 16u << 20;
    /* Keeping a large image split at 16 MiB can leave enough free memory
     * overall but no large contiguous run. Prefer packing the whole image
     * high while retaining its original virtual addresses. */
    bool mapped_low = false;
    if (standard && image_end > reserve_start) {
        uint32_t mapped_end = image_end;
        mapped_low = mm_map_low_image(reserve_start,
                                      (mapped_end - reserve_start) / MM_PAGE_SIZE,
                                      image_end);
        if (!mapped_low && image_end > dma_limit) {
            mapped_end = dma_limit;
            mapped_low = mm_map_low_image(reserve_start,
                                          (mapped_end - reserve_start) / MM_PAGE_SIZE,
                                          image_end);
        }
        if (mapped_low) {
            kprintf("  XBE: preserved low physical RAM from %08x to %08x\n",
                    reserve_start, mapped_end - 1);
            reserve_start = mapped_end;
        }
    }
    uint32_t image_pages = image_end > reserve_start ?
                           (image_end - reserve_start) / MM_PAGE_SIZE : 0;
    if (image_pages && !mm_alloc_pages_at(reserve_start, image_pages)) {
        if (mapped_low) {
            mm_unmap_low_image();
        }
        kprintf("  XBE: fixed image pages unavailable at %08x\n", reserve_start);
        return XBE_NO_MEMORY;
    }

    uint8_t *image = (uint8_t *)(uintptr_t)base;
    memset(image, 0, image_size);
    status = file->read(file->context, 0, image, headers_size);
    enum xbe_result result = read_error(status);
    if (status == XBE_READ_OK) {
        result = load_sections(file, image, base, headers_size, image_size,
                               section_table - base, count, entry, thunk,
                               tls, section_loaded);
        if (result == XBE_OK && unsupported) {
            result = XBE_UNSUPPORTED;
        }
        if (result == XBE_OK) {
            if (mapped_low) {
                kprintf("  XBE: deferred %u zero-filled image pages\n",
                        mm_defer_zero_image_pages());
            }
            uint32_t stack_pages = ((uint64_t)stack_reserve + XBE_STACK_OVERHEAD +
                                    MM_PAGE_SIZE - 1) / MM_PAGE_SIZE;
            uint8_t *stack = mm_alloc_pages(stack_pages);
            if (!stack) {
                kprintf("  XBE: could not allocate title stack\n");
                result = XBE_NO_MEMORY;
            } else {
                uint8_t *top = stack + stack_pages * MM_PAGE_SIZE;
                struct xbe_tls thread = {0};
                result = xbe_tls_prepare(&thread, base, image_size, tls, stack, top, 0, 0);
                if (result == XBE_OK) {
                    kprintf("  XBE: image loaded at %08x\n", base);
                    xbox_kernel_begin(thread.selector, base, image_size, file,
                                      section_table, count, section_loaded);
                    xbox_threads_begin(base, image_size, tls, &thread, entry);
                    *exit_code = xbox_threads_run(entry, thread.stack_top, thread.selector);
                    xbox_threads_finish(*exit_code, stack, stack_pages);
                    xbox_kernel_finish();
                    xbox_exports_finish();
                    xbe_tls_release(&thread);
                } else {
                    mm_free_pages(stack, stack_pages);
                }
            }
        }
    }

    if (image_pages) {
        mm_free_pages((void *)(uintptr_t)reserve_start, image_pages);
    }
    if (mapped_low) {
        mm_unmap_low_image();
    }

    return result;
}

const char *xbe_result_string(enum xbe_result result)
{
    switch (result) {
    case XBE_OK: return "success";
    case XBE_IO: return "file read failed";
    case XBE_FORMAT: return "invalid image layout";
    case XBE_UNSUPPORTED: return "unsupported image features";
    case XBE_NO_MEMORY: return "image address unavailable";
    case XBE_IMPORT: return "invalid or unsupported kernel import";
    case XBE_CORRUPT: return "file system is damaged (bad cluster chain)";
    }
    return "unknown error";
}
