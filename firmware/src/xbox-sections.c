/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * XeLoadSection / XeUnloadSection: load and release XBE sections on demand.
 *
 * Section header layout (0x38 bytes) from xboxdevwiki's XBE page: flags,
 * virtual address and size, raw (file) address and size, name address,
 * reference count, head/tail shared-page reference count addresses,
 * digest. Signatures from XboxDev/nxdk's xboxkrnl.h. Original code.
 *
 * Only "preload" sections are loaded at launch, plus any section holding
 * the entry point or kernel imports. Each loaded section has reference
 * count 1. XeLoadSection reads a section from the title's file the first
 * time and counts further loads; XeUnloadSection counts down and clears
 * the section's memory when the count reaches zero. The head/tail page
 * counters are kept up to date for titles that read them.
 */
#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "kapi.h"
#include "mm.h"
#include "xbox-kernel.h"

#define STDCALL __attribute__((stdcall))
#define STATUS_SUCCESS            0x00000000u
#define STATUS_INVALID_PARAMETER  0xC000000Du
#define STATUS_NO_MEMORY          0xC0000017u
#define STATUS_UNEXPECTED_IO_ERROR 0xC00000E9u
#define SECTION_HEADER_SIZE 0x38u

struct section_header {
    uint32_t flags, address, size, raw_address, raw_size, name;
    uint32_t references;
    uint32_t head_references, tail_references;  /* addresses of uint16 */
    uint8_t digest[20];
};
_Static_assert(sizeof(struct section_header) == SECTION_HEADER_SIZE,
               "XBE section header");

void *memset(void *dst, int c, size_t n);

static const struct xbe_source *file;
static uint32_t base, size, table, count;
static struct kapi_mutex lock;

static bool in_image(uint32_t address, uint32_t bytes)
{
    return address >= base && bytes <= size && address - base <= size - bytes;
}

static struct section_header *lookup(const void *header)
{
    uint32_t address = (uint32_t)header;
    if (!file || address < table ||
        address >= table + count * SECTION_HEADER_SIZE ||
        (address - table) % SECTION_HEADER_SIZE != 0) {
        return NULL;
    }
    struct section_header *s = (struct section_header *)header;
    return in_image(s->address, s->size) ? s : NULL;
}

static void adjust_page_count(uint32_t address, int delta)
{
    if (!address || !in_image(address, sizeof(uint16_t))) {
        return;
    }
    uint16_t *counter = (uint16_t *)address;
    if (delta > 0 || *counter > 0) {
        *counter = (uint16_t)(*counter + delta);
    }
}

static void print_name(const struct section_header *s, const char *action)
{
    char name[17] = "?";
    if (in_image(s->name, 1)) {
        uint32_t i = 0;
        const char *src = (const char *)s->name;
        while (i < 16 && in_image(s->name + i, 1) && src[i] >= 0x20 &&
               src[i] < 0x7F) {
            name[i] = src[i];
            i++;
        }
        name[i ? i : 1] = '\0';
    }
    kprintf("  [kernel] %s section %s\n", action, name);
}

void xbox_sections_begin(const struct xbe_source *source, uint32_t image_base,
                         uint32_t image_size, uint32_t section_table,
                         uint32_t section_count, const uint8_t *loaded)
{
    file = source;
    base = image_base;
    size = image_size;
    table = section_table;
    count = section_count;
    for (uint32_t i = 0; i < count; i++) {
        struct section_header *s =
            (struct section_header *)(table + i * SECTION_HEADER_SIZE);
        s->references = 0;
        if (loaded[i]) {
            s->references = 1;
            adjust_page_count(s->head_references, +1);
            adjust_page_count(s->tail_references, +1);
        }
    }
}

void xbox_sections_finish(void)
{
    file = NULL;
}

bool xbox_section_is_loaded_at_start(uint32_t flags)
{
    return (flags & XBE_SECTION_PRELOAD) != 0;
}

static uint32_t STDCALL xe_load_section(void *header)
{
    kapi_mutex_lock(&lock, KAPI_WAIT_FOREVER);
    struct section_header *s = lookup(header);
    uint32_t status = STATUS_INVALID_PARAMETER;

    if (s) {
        status = STATUS_SUCCESS;
        if (s->references == 0 && !mm_ram_range_writable(s->address, s->size)) {
            status = STATUS_NO_MEMORY;
        } else if (s->references == 0) {
            uint32_t bytes = s->raw_size < s->size ? s->raw_size : s->size;
            memset((void *)s->address, 0, s->size);
            if (bytes && file->read(file->context, s->raw_address,
                                    (void *)s->address, bytes) != XBE_READ_OK) {
                status = STATUS_UNEXPECTED_IO_ERROR;
            } else {
                adjust_page_count(s->head_references, +1);
                adjust_page_count(s->tail_references, +1);
                print_name(s, "loaded");
            }
        }
        if (status == STATUS_SUCCESS) {
            s->references++;
        }
    }
    kapi_mutex_unlock(&lock);
    return status;
}

static uint32_t STDCALL xe_unload_section(void *header)
{
    kapi_mutex_lock(&lock, KAPI_WAIT_FOREVER);
    struct section_header *s = lookup(header);
    uint32_t status = STATUS_INVALID_PARAMETER;

    if (s && s->references > 0) {
        status = STATUS_SUCCESS;
        if (--s->references == 0) {
            memset((void *)s->address, 0, s->size);
            adjust_page_count(s->head_references, -1);
            adjust_page_count(s->tail_references, -1);
            print_name(s, "released");
        }
    }
    kapi_mutex_unlock(&lock);
    return status;
}

uint32_t xbox_section_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 327: return (uint32_t)xe_load_section;
    case 328: return (uint32_t)xe_unload_section;
    default:  return 0;
    }
}
