/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Guest view of CopperMine's linked kernel, constructed before paging.
 * Layout: Microsoft PE/COFF specification and xboxdevwiki.net/Kernel.
 * The public nxdk ordinal list is shared with the XBE import binder. */
#include <stddef.h>
#include "kernel-image.h"
#include "mm.h"
#include "xbox-exports.h"
#include "xbox-kernel-table.h"

extern uint8_t __text_start[], __text_end[], __data_start[], __data_end[];
extern uint8_t __data_load[], __kernel_data_end[];
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);

enum {
    PE_I386 = 0x14c, PE32 = 0x10b, PE_XBOX = 14,
    PE_TEXT = 0x60000020, PE_RODATA = 0x40000040, PE_DATA = 0xc0000040,
    TEXT_RVA = MM_PAGE_SIZE,
};

struct dos_header {
    uint16_t magic;
    uint8_t unused[38];
    uint32_t bss_size, data_size, data_load, data_address, reserved, nt_offset;
};

struct coff_header {
    uint16_t machine, sections;
    uint32_t timestamp, symbols, symbol_count;
    uint16_t optional_size, characteristics;
};

struct pe_directory {
    uint32_t rva, size;
};

struct optional_header {
    uint16_t magic;
    uint8_t linker_major, linker_minor;
    uint32_t code_size, initialized_data, uninitialized_data;
    uint32_t entry, code_base, data_base, image_base, section_align, file_align;
    uint16_t os_major, os_minor, image_major, image_minor, subsystem_major, subsystem_minor;
    uint32_t win32_version, image_size, headers_size, checksum;
    uint16_t subsystem, dll_flags;
    uint32_t stack_reserve, stack_commit, heap_reserve, heap_commit, loader_flags, directory_count;
    struct pe_directory directories[16];
};

struct pe_section {
    char name[8];
    uint32_t size, rva, raw_size, raw_offset, relocations, lines;
    uint16_t relocation_count, line_count;
    uint32_t characteristics;
};

struct pe_headers {
    struct dos_header dos;
    uint32_t signature;
    struct coff_header coff;
    struct optional_header optional;
    struct pe_section sections[3];
};

struct pe_exports {
    uint32_t flags, timestamp;
    uint16_t major, minor;
    uint32_t name, ordinal_base, function_count, name_count;
    uint32_t functions, names, name_ordinals;
    char module[16];
    uint32_t addresses[];
};

_Static_assert(offsetof(struct dos_header, nt_offset) == 0x3c, "DOS e_lfanew");
_Static_assert(sizeof(struct coff_header) == 20 && sizeof(struct optional_header) == 224,
               "PE32 file and optional headers");
_Static_assert(sizeof(struct pe_section) == 40 && sizeof(struct pe_headers) <= TEXT_RVA,
               "PE section table must fit in the headers");
_Static_assert(offsetof(struct pe_exports, module) == 40, "PE export directory");

struct kernel_image_layout kernel_image;

static uint32_t page_align(uint32_t size)
{
    return (size + MM_PAGE_SIZE - 1) & ~(MM_PAGE_SIZE - 1);
}

bool kernel_image_build(void *physical_base, uint32_t capacity)
{
    uint32_t text = (uintptr_t)__text_start, data = (uintptr_t)__data_start;
    uint32_t text_size = (uintptr_t)__text_end - text;
    uint32_t data_size = (uintptr_t)__kernel_data_end - data;
    uint32_t initialized = (uintptr_t)__data_end - data;
    uint32_t exports_rva = TEXT_RVA + page_align(text_size);
    uint32_t data_rva = exports_rva + MM_PAGE_SIZE;
    uint32_t image_size = data_rva + page_align(data_size);
    uint32_t slots = xbox_kernel_exports[xbox_kernel_export_count - 1].ordinal;
    uint32_t exports_size = sizeof(struct pe_exports) + slots * sizeof(uint32_t);
    if (image_size > capacity || exports_size > MM_PAGE_SIZE) {
        return false;
    }

    memset(physical_base, 0, data_rva);
    struct pe_headers *h = physical_base;
    h->dos = (struct dos_header){
        .magic = 0x5a4d, .nt_offset = offsetof(struct pe_headers, signature),
        .bss_size = data_size - initialized, .data_size = initialized,
        .data_load = (uintptr_t)__data_load, .data_address = KERNEL_IMAGE_BASE + data_rva,
    };
    h->signature = 0x4550;
    h->coff = (struct coff_header){
        .machine = PE_I386, .sections = sizeof(h->sections) / sizeof(h->sections[0]),
        .optional_size = sizeof(h->optional), .characteristics = 0x103, /* fixed 32-bit executable */
    };
    h->optional = (struct optional_header){
        .magic = PE32, .code_size = page_align(text_size),
        .initialized_data = MM_PAGE_SIZE + page_align(initialized),
        .uninitialized_data = data_size - initialized,
        /* linker.ld puts the 32-bit entry first in .text. The first
         * initialized data in the PE is the ordinal export directory. */
        .entry = TEXT_RVA, .code_base = TEXT_RVA, .data_base = exports_rva,
        .image_base = KERNEL_IMAGE_BASE, .section_align = MM_PAGE_SIZE, .file_align = MM_PAGE_SIZE,
        .image_size = image_size, .headers_size = TEXT_RVA, .subsystem = PE_XBOX,
        .directory_count = 16, .directories = { {exports_rva, exports_size} },
    };
    h->sections[0] = (struct pe_section){
        .name = ".text", .size = text_size, .rva = TEXT_RVA,
        .raw_size = page_align(text_size), .raw_offset = TEXT_RVA, .characteristics = PE_TEXT,
    };
    h->sections[1] = (struct pe_section){
        .name = ".edata", .size = exports_size, .rva = exports_rva,
        .raw_size = MM_PAGE_SIZE, .raw_offset = exports_rva, .characteristics = PE_RODATA,
    };
    h->sections[2] = (struct pe_section){
        .name = ".data", .size = data_size, .rva = data_rva,
        .raw_size = page_align(initialized), .raw_offset = data_rva, .characteristics = PE_DATA,
    };
    memcpy((uint8_t *)physical_base + TEXT_RVA, __text_start, text_size);

    struct pe_exports *exports = (void *)((uint8_t *)physical_base + exports_rva);
    exports->name = exports_rva + offsetof(struct pe_exports, module);
    memcpy(exports->module, "xboxkrnl.exe", sizeof("xboxkrnl.exe"));
    exports->ordinal_base = 1;
    exports->function_count = slots;
    exports->functions = exports_rva + offsetof(struct pe_exports, addresses);
    for (unsigned i = 0; i < xbox_kernel_export_count; i++) {
        uint32_t ordinal = xbox_kernel_exports[i].ordinal;
        uint32_t address = xbox_export_address(ordinal);
        if (!address) {
            address = xbox_kernel_fallback_address(ordinal);
        }
        uint32_t rva;
        if (address - text < text_size) {
            rva = TEXT_RVA + (address - text);
        } else if (address - data < data_size) {
            rva = data_rva + (address - data);
        } else {
            return false;
        }
        exports->addresses[ordinal - 1] = rva;
    }
    kernel_image = (struct kernel_image_layout){ exports_rva, data_rva, data, image_size };
    return true;
}
