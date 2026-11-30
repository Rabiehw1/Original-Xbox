/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Single-vCPU Xbox diagnostic. Observe translated CPU loads/stores without
 * reading guest code or issuing any additional guest memory transactions. */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/memopidx.h"
#include "exec/target_page.h"
#include "qemu/plugin-memory.h"
#include "system/reset.h"
#include "hw/xbox/operand-trace.h"

#if defined(XBOX) && defined(CONFIG_TCG) && !defined(TARGET_X86_64)
bool xbox_operand_trace_enabled;
struct writer_page {
    uint32_t pc[TARGET_PAGE_SIZE];
    uint16_t fs[TARGET_PAGE_SIZE];
    uint8_t value[TARGET_PAGE_SIZE];
};
static struct writer_page **pages;
static size_t page_count;
static bool allocation_warning;
static uint64_t reads[XBOX_POLL_END - XBOX_POLL_FIRST], visits;

static void reset_history(void *unused)
{
    for (size_t i = 0; i < page_count; i++) {
        g_clear_pointer(&pages[i], g_free);
    }
    memset(reads, 0, sizeof(reads));
    visits = 0;
    allocation_warning = false;
    fprintf(stderr, "[operand-trace] new CPU history, PC range %08x..%08x; "
            "writer PCs cover translated CPU stores; device/DMA and internal "
            "helper accesses are outside this trace\n", XBOX_POLL_FIRST,
            XBOX_POLL_END - 1);
}

void xbox_operand_trace_init(uint64_t ram_bytes)
{
    page_count = DIV_ROUND_UP(ram_bytes, TARGET_PAGE_SIZE);
    pages = g_new0(struct writer_page *, page_count);
    xbox_operand_trace_enabled = true;
    qemu_register_reset(reset_history, NULL);
}

static bool report_sample(uint64_t count)
{
    return count <= 4 || (count & (count - 1)) == 0;
}

void helper_xbox_poll_visit(uint32_t pc)
{
    if (report_sample(++visits)) {
        fprintf(stderr, "[operand-trace] executed pc=%08x count=%" PRIu64 "\n",
                pc, visits);
    }
}

void helper_xbox_operand(CPUX86State *env, uint32_t pc, uint32_t va,
                         uint32_t info, uint64_t low, uint64_t high)
{
    bool store = info & XBOX_TRACE_STORE;
    MemOpIdx oi = info & ~XBOX_TRACE_STORE;
    unsigned size = memop_size(get_memop(oi));
    unsigned width = size;
    uint8_t bytes[16];

    if (!store) {
        uint64_t count = ++reads[pc - XBOX_POLL_FIRST];
        if (!report_sample(count)) {
            return;
        }
        fprintf(stderr, "[operand-trace] read pc=%08x va=%08x bytes=%u "
                "low32=%08x fs=%04x count=%" PRIu64 "\n", pc, va, size,
                (uint32_t)low & (size == 1 ? 0xffu : size == 2 ? 0xffffu : UINT32_MAX),
                env->segs[R_FS].selector, count);
    }

    for (unsigned i = 0; i < width; i++) {
        unsigned pos = (get_memop(oi) & MO_BSWAP) == MO_BE ? width - 1 - i : i;
        bytes[i] = (pos < 8 ? low : high) >> (8 * (pos % 8));
    }

    /* Resolve each touched page separately: even consecutive virtual bytes
     * can live in disjoint frames. Never attribute a device access to RAM. */
    while (size) {
        struct qemu_plugin_hwaddr hw;
        unsigned offset = va & ~TARGET_PAGE_MASK;
        unsigned span = MIN(size, TARGET_PAGE_SIZE - offset);
        if (tlb_plugin_lookup(env_cpu(env), va, get_mmuidx(oi), store, &hw) &&
            !hw.is_io && (hw.phys_addr >> TARGET_PAGE_BITS) < page_count) {
            struct writer_page **page = &pages[hw.phys_addr >> TARGET_PAGE_BITS];
            if (store) {
                if (!*page) {
                    *page = g_try_new0(struct writer_page, 1);
                    if (!*page && !allocation_warning) {
                        fprintf(stderr, "[operand-trace] low host memory: incomplete store history\n");
                        allocation_warning = true;
                    }
                }
                for (unsigned i = 0; *page && i < span; i++) {
                    (*page)->fs[offset + i] = env->segs[R_FS].selector;
                    (*page)->pc[offset + i] = pc;
                    (*page)->value[offset + i] = bytes[width - size + i];
                }
            } else {
                for (unsigned i = 0; i < span;) {
                    uint32_t writer = *page ? (*page)->pc[offset + i] : 0;
                    unsigned fs = *page ? (*page)->fs[offset + i] : 0;
                    unsigned end = i + 1;
                    while (end < span && (!*page || ((*page)->pc[offset + end] == writer &&
                                                     (*page)->fs[offset + end] == fs))) {
                        end++;
                    }
                    const char *note = "";
                    if (!writer) {
                        note = " (unknown)";
                    } else if (memcmp(&(*page)->value[offset + i],
                                      &bytes[width - size + i], end - i)) {
                        note = " (value changed since observed store)";
                    }
                    fprintf(stderr, "[operand-trace]   pa=%08" PRIx64
                            " bytes=%u last-observed-cpu-store=%08x writer-fs=%04x%s\n",
                            (uint64_t)hw.phys_addr + i, end - i, writer, fs, note);
                    i = end;
                }
            }
        } else if (!store) {
            fprintf(stderr, "[operand-trace]   va=%08x bytes=%u outside tracked RAM\n",
                    va, span);
        }
        va += span;
        size -= span;
    }
}
#endif
