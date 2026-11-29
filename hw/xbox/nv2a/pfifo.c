/*
 * QEMU Geforce NV2A implementation
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2018-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "nv2a_int.h"
#include <glib/gstdio.h>
#ifdef _WIN32
#include <share.h>
#endif

typedef struct RAMHTEntry {
    hwaddr instance;
    enum FIFOEngine engine;
    unsigned int channel_id : 5;
} RAMHTEntry;

static void pfifo_run_pusher(NV2AState *d);
static bool ramht_lookup(NV2AState *d, uint32_t handle, RAMHTEntry *entry);

#define PFIFO_TRACE_SEGMENT_BYTES (8 * MiB)

static void pfifo_trace_start_segment(NV2AState *d)
{
#ifdef _WIN32
    /* The log uploader reads this stream while PFIFO is still writing it. */
    g_autofree gunichar2 *path =
        g_utf8_to_utf16(d->pfifo.trace_path, -1, NULL, NULL, NULL);
    if (!path) {
        fprintf(stderr, "NV2A: GPU trace path is not valid UTF-8\n");
        return;
    }
    FILE *file = _wfsopen((const wchar_t *)path, L"wb", _SH_DENYWR);
#else
    FILE *file = g_fopen(d->pfifo.trace_path, "wb");
#endif
    if (!file) {
        fprintf(stderr, "NV2A: could not open GPU trace: %s\n", strerror(errno));
        return;
    }
    d->pfifo.trace_file = file;
    int count = fprintf(file, "CopperMine PFIFO trace v1 segment=%" PRIu64 "\n",
                        ++d->pfifo.trace_segment);
    d->pfifo.trace_bytes = MAX(count, 0);
}

void pfifo_trace_open(NV2AState *d, const char *dir)
{
    if (!dir) {
        return;
    }
    d->pfifo.trace_path = g_build_filename(dir, "gpu-trace.log", NULL);
    d->pfifo.trace_earlier_path = g_build_filename(dir, "gpu-trace-earlier.log",
                                                    NULL);
    pfifo_trace_start_segment(d);
}

void pfifo_trace_close(NV2AState *d)
{
    if (d->pfifo.trace_file) {
        fclose(d->pfifo.trace_file);
        d->pfifo.trace_file = NULL;
    }
    g_clear_pointer(&d->pfifo.trace_path, g_free);
    g_clear_pointer(&d->pfifo.trace_earlier_path, g_free);
}

/* The FIFO lock serializes GPU execution and guest register writes. */
G_GNUC_PRINTF(2, 3)
static void pfifo_trace(NV2AState *d, const char *format, ...)
{
    FILE *file = d->pfifo.trace_file;
    if (!file) {
        return;
    }
    va_list args;
    va_start(args, format);
    int count = vfprintf(file, format, args);
    va_end(args);
    if (count < 0) {
        fprintf(stderr, "NV2A: could not write GPU trace: %s\n",
                strerror(errno));
        pfifo_trace_close(d);
        return;
    }
    d->pfifo.trace_bytes += count;
    if (d->pfifo.trace_bytes >= PFIFO_TRACE_SEGMENT_BYTES) {
        fclose(file);
        d->pfifo.trace_file = NULL;
        if (g_rename(d->pfifo.trace_path, d->pfifo.trace_earlier_path) == 0) {
            pfifo_trace_start_segment(d);
        } else {
            fprintf(stderr, "NV2A: could not rotate GPU trace: %s\n",
                    strerror(errno));
        }
    }
}

static void pfifo_trace_flush(NV2AState *d)
{
    if (d->pfifo.trace_file && fflush(d->pfifo.trace_file) != 0) {
        fprintf(stderr, "NV2A: could not flush GPU trace: %s\n", strerror(errno));
        pfifo_trace_close(d);
    }
}

void pfifo_trace_mmio(NV2AState *d, const char *block, hwaddr addr,
                     uint64_t value, unsigned int size)
{
    pfifo_trace(d, "%s write addr=%05" HWADDR_PRIx " size=%u value=%08" PRIx64
                " get=%08x put=%08x\n", block, addr, size, value,
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET],
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT]);
}

/* Caller holds the PFIFO lock. USER and CACHE1 alias the DMA cursors. */
void pfifo_write_dma_reg(NV2AState *d, uint32_t reg, uint32_t value)
{
    if (d->pfifo.regs[reg] != value) {
        unsigned int i = d->pfifo.dma_write_count++ %
                         ARRAY_SIZE(d->pfifo.dma_writes);
        d->pfifo.dma_writes[i] = (PFIFODmaHistory) {
            .get = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET],
            .put = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT],
            .key = reg,
            .value = value,
        };
        if (reg == NV_PFIFO_CACHE1_DMA_PUT &&
            value < d->pfifo.dma_writes[i].put) {
            d->pfifo.dma_last_rewind = d->pfifo.dma_writes[i];
            hwaddr instance = GET_MASK(d->pfifo.regs[NV_PFIFO_CACHE1_DMA_INSTANCE],
                                       NV_PFIFO_CACHE1_DMA_INSTANCE_ADDRESS) << 4;
            DMAObject dma = nv_dma_load(d, instance);
            hwaddr offset = d->pfifo.dma_last_rewind.put;
            hwaddr address = (dma.address & 0x07ffffffu) + offset;
            d->pfifo.dma_rewind_word_valid =
                offset + sizeof(uint32_t) <= dma.limit + 1 &&
                address + sizeof(uint32_t) <= memory_region_size(d->vram);
            if (d->pfifo.dma_rewind_word_valid) {
                d->pfifo.dma_rewind_word = ldl_le_p(d->vram_ptr + address);
            }
            uint32_t get = d->pfifo.dma_last_rewind.get;
            uint32_t old_put = d->pfifo.dma_last_rewind.put;
            uint32_t sub = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_SUBROUTINE];
            uint32_t push = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUSH];
            if (!d->pfifo.dma_tail_active &&
                (push & NV_PFIFO_CACHE1_DMA_PUSH_ACCESS) &&
                !(push & NV_PFIFO_CACHE1_DMA_PUSH_STATUS) &&
                !(sub & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE) &&
                !((get | old_put | value) & 3) && value < get &&
                get <= old_put && old_put - get <= sizeof(d->pfifo.dma_tail) &&
                offset <= dma.limit + 1 && address <= memory_region_size(d->vram)) {
                memcpy(d->pfifo.dma_tail, d->vram_ptr + address - (old_put - get),
                       old_put - get);
                d->pfifo.dma_tail_start = get;
                d->pfifo.dma_tail_end = old_put;
                d->pfifo.dma_tail_head_put = value;
                d->pfifo.dma_tail_active = true;
                pfifo_trace(d, "preserve wrapped tail get=%08x old-put=%08x "
                            "new-put=%08x\n", get, old_put, value);
            }
        }
        if (reg == NV_PFIFO_CACHE1_DMA_INSTANCE || reg == NV_PFIFO_CACHE1_PUSH1 ||
            reg == NV_PFIFO_MODE ||
            (reg == NV_PFIFO_CACHE1_DMA_GET && value < d->pfifo.dma_tail_start)) {
            d->pfifo.dma_tail_active = false;
        }
    }
    if (reg != NV_PFIFO_CACHE1_DMA_PUT) {
        d->pfifo.dma_generation++;
    }
    d->pfifo.regs[reg] = value;
}

static void pfifo_log_dma_history(NV2AState *d)
{
    const PFIFODmaHistory *rewind = &d->pfifo.dma_last_rewind;
    if (rewind->key) {
        fprintf(stderr, "NV2A: PFIFO last backward PUT old-put=%08x "
                "new-put=%08x get=%08x old-put-word=%08x valid=%u\n",
                rewind->put, rewind->value, rewind->get,
                d->pfifo.dma_rewind_word_valid ? d->pfifo.dma_rewind_word : 0,
                d->pfifo.dma_rewind_word_valid);
    }
    uint64_t end = d->pfifo.dma_write_count;
    unsigned int size = ARRAY_SIZE(d->pfifo.dma_writes);
    for (uint64_t i = end - MIN(end, size); i < end; i++) {
        const PFIFODmaHistory *write = &d->pfifo.dma_writes[i % size];
        fprintf(stderr, "NV2A: PFIFO write reg=%04x value=%08x "
                "old-get=%08x old-put=%08x\n", write->key, write->value,
                write->get, write->put);
    }
    end = d->pfifo.dma_command_count;
    size = ARRAY_SIZE(d->pfifo.dma_commands);
    for (uint64_t i = end - MIN(end, size); i < end; i++) {
        const PFIFODmaHistory *cmd = &d->pfifo.dma_commands[i % size];
        fprintf(stderr, "NV2A: PFIFO command get=%08x put=%08x word=%08x "
                "subroutine=%08x\n", cmd->get, cmd->put, cmd->key, cmd->value);
    }
}

/* PFIFO - MMIO and DMA FIFO submission to PGRAPH and VPE */
uint64_t pfifo_read(void *opaque, hwaddr addr, unsigned int size)
{
    NV2AState *d = (NV2AState *)opaque;

    qemu_mutex_lock(&d->pfifo.lock);

    uint64_t r = 0;
    switch (addr) {
    case NV_PFIFO_INTR_0:
        r = d->pfifo.pending_interrupts;
        break;
    case NV_PFIFO_INTR_EN_0:
        r = d->pfifo.enabled_interrupts;
        break;
    case NV_PFIFO_RUNOUT_STATUS:
        r = NV_PFIFO_RUNOUT_STATUS_LOW_MARK; /* low mark empty */
        break;
    case NV_PFIFO_CACHE1_DMA_CTL:
        /* No pushbuffer address translation is cached, so always valid */
        r = d->pfifo.regs[addr] | NV_PFIFO_CACHE1_DMA_CTL_VALID;
        break;
    default:
        r = d->pfifo.regs[addr];
        break;
    }

    qemu_mutex_unlock(&d->pfifo.lock);

    nv2a_reg_log_read(NV_PFIFO, addr, size, r);
    return r;
}

void pfifo_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    NV2AState *d = (NV2AState *)opaque;

    nv2a_reg_log_write(NV_PFIFO, addr, size, val);

    qemu_mutex_lock(&d->pfifo.lock);
    pfifo_trace_mmio(d, "PFIFO", addr, val, size);

    switch (addr) {
    case NV_PFIFO_INTR_0:
        d->pfifo.pending_interrupts &= ~val;
        nv2a_update_irq(d);
        break;
    case NV_PFIFO_INTR_EN_0:
        d->pfifo.enabled_interrupts = val;
        nv2a_update_irq(d);
        break;
    case NV_PFIFO_MODE:
    case NV_PFIFO_CACHE1_PUSH1:
    case NV_PFIFO_CACHE1_DMA_STATE:
    case NV_PFIFO_CACHE1_DMA_INSTANCE:
    case NV_PFIFO_CACHE1_DMA_GET:
    case NV_PFIFO_CACHE1_DMA_PUT:
    case NV_PFIFO_CACHE1_DMA_SUBROUTINE:
    case NV_PFIFO_CACHE1_DMA_DCOUNT:
        pfifo_write_dma_reg(d, addr, val);
        break;
    default:
        d->pfifo.regs[addr] = val;
        break;
    }

    pfifo_kick(d);

    qemu_mutex_unlock(&d->pfifo.lock);
}

void pfifo_kick(NV2AState *d)
{
    d->pfifo.fifo_kick = true;
    qemu_cond_broadcast(&d->pfifo.fifo_cond);
}

static bool can_fifo_access(NV2AState *d) {
    return qatomic_read(&d->pgraph.regs_[NV_PGRAPH_FIFO]) &
           NV_PGRAPH_FIFO_ACCESS;
}

/* If NV097_FLIP_STALL was executed, check if the flip has completed.
 * This will usually happen in the VSYNC interrupt handler.
 */
static bool is_flip_stall_complete(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;

    uint32_t s = pgraph_reg_r(pg, NV_PGRAPH_SURFACE);

    NV2A_DPRINTF("flip stall read: %d, write: %d, modulo: %d\n",
        GET_MASK(s, NV_PGRAPH_SURFACE_READ_3D),
        GET_MASK(s, NV_PGRAPH_SURFACE_WRITE_3D),
        GET_MASK(s, NV_PGRAPH_SURFACE_MODULO_3D));

    if (GET_MASK(s, NV_PGRAPH_SURFACE_READ_3D)
        != GET_MASK(s, NV_PGRAPH_SURFACE_WRITE_3D)) {
        return true;
    }

    return false;
}

static bool pfifo_stall_for_flip(NV2AState *d)
{
    bool should_stall = false;

    if (qatomic_read(&d->pgraph.waiting_for_flip)) {
        qemu_mutex_lock(&d->pgraph.lock);
        if (!is_flip_stall_complete(d)) {
            should_stall = true;
        } else {
            d->pgraph.waiting_for_flip = false;
        }
        qemu_mutex_unlock(&d->pgraph.lock);
    }

    return should_stall;
}

static bool pfifo_puller_should_stall(NV2AState *d)
{
    return pfifo_stall_for_flip(d) || qatomic_read(&d->pgraph.waiting_for_nop) ||
           qatomic_read(&d->pgraph.waiting_for_context_switch) ||
           !can_fifo_access(d);
}

/* Called by the PFIFO thread with the PFIFO lock held. */
static void pfifo_raise_irq(NV2AState *d, uint32_t interrupt)
{
    /* IRQ routing requires the BQL. Release the FIFO lock while updating it. */
    qemu_mutex_unlock(&d->pfifo.lock);
    bql_lock();
    d->pfifo.pending_interrupts |= interrupt;
    nv2a_update_irq(d);
    bql_unlock();
    qemu_mutex_lock(&d->pfifo.lock);
}

static void pfifo_ramht_error(NV2AState *d, uint32_t method, uint32_t handle)
{
    pfifo_trace(d, "RAMHT error method=%04x handle=%08x\n", method, handle);
    static unsigned int logged;
    if (logged < 8) {
        logged++;
        unsigned int channel_id = GET_MASK(d->pfifo.regs[NV_PFIFO_CACHE1_PUSH1],
                                           NV_PFIFO_CACHE1_PUSH1_CHID);
        fprintf(stderr, "NV2A: PFIFO RAMHT lookup failed (channel=%u "
                "method=%04x handle=%08x ramht=%08x)\n", channel_id, method,
                handle, d->pfifo.regs[NV_PFIFO_RAMHT]);
    }

    pfifo_raise_irq(d, NV_PFIFO_INTR_0_CACHE_ERROR);
}

static ssize_t pfifo_run_puller(NV2AState *d, uint32_t method_entry,
                                uint32_t parameter, uint32_t *parameters,
                                size_t num_words_available,
                                size_t max_lookahead_words)
{
    if (pfifo_puller_should_stall(d)) {
        return -1;
    }

    uint32_t *pull0 = &d->pfifo.regs[NV_PFIFO_CACHE1_PULL0];
    uint32_t *pull1 = &d->pfifo.regs[NV_PFIFO_CACHE1_PULL1];
    uint32_t *engine_reg = &d->pfifo.regs[NV_PFIFO_CACHE1_ENGINE];
    uint32_t *status = &d->pfifo.regs[NV_PFIFO_CACHE1_STATUS];
    ssize_t num_proc = -1;

    // TODO think more about locking

    if (!GET_MASK(*pull0, NV_PFIFO_CACHE1_PULL0_ACCESS) ||
        (*status & NV_PFIFO_CACHE1_STATUS_LOW_MARK)) {
        return -1;
    }

    uint32_t method = method_entry & 0x1FFC;
    uint32_t subchannel =
        GET_MASK(method_entry, NV_PFIFO_CACHE1_METHOD_SUBCHANNEL);
    bool inc = !GET_MASK(method_entry, NV_PFIFO_CACHE1_METHOD_TYPE);

    /* Method 0 binds an object. Methods 0x180 through 0x1fc take handles. */
    bool takes_object = method == 0 || (method >= 0x180 && method < 0x200);
    RAMHTEntry entry;
    if (takes_object && !ramht_lookup(d, parameter, &entry)) {
        pfifo_ramht_error(d, method, parameter);
        return -1;
    }

    if (method == 0) {
        if (entry.engine != ENGINE_GRAPHICS) {
            return -EINVAL;
        }

        /* the engine is bound to the subchannel */
        SET_MASK(*engine_reg, 3u << (4*subchannel), entry.engine);
        SET_MASK(*pull1, NV_PFIFO_CACHE1_PULL1_ENGINE, entry.engine);

        // TODO: this is fucked
        qemu_mutex_unlock(&d->pfifo.lock);
        qemu_mutex_lock(&d->pgraph.lock);

        // Switch contexts if necessary
        if (can_fifo_access(d)) {
            pgraph_context_switch(d, entry.channel_id);
            if (!d->pgraph.waiting_for_context_switch) {
                num_proc =
                    pgraph_method(d, subchannel, 0, entry.instance, parameters,
                                  num_words_available, max_lookahead_words, inc);
            }
        }

        qemu_mutex_unlock(&d->pgraph.lock);
        qemu_mutex_lock(&d->pfifo.lock);

    } else if (method >= 0x100) {
        // method passed to engine

        if (takes_object) {
            parameter = entry.instance;
        }

        enum FIFOEngine engine = GET_MASK(*engine_reg, 3u << (4*subchannel));
        if (engine != ENGINE_GRAPHICS) {
            return -EINVAL;
        }
        SET_MASK(*pull1, NV_PFIFO_CACHE1_PULL1_ENGINE, engine);

        // TODO: this is fucked
        qemu_mutex_unlock(&d->pfifo.lock);
        qemu_mutex_lock(&d->pgraph.lock);

        if (can_fifo_access(d)) {
            num_proc =
                pgraph_method(d, subchannel, method, parameter, parameters,
                              num_words_available, max_lookahead_words, inc);
        }

        qemu_mutex_unlock(&d->pgraph.lock);
        qemu_mutex_lock(&d->pfifo.lock);
    } else {
        return -EINVAL;
    }

    return num_proc;
}

static bool pfifo_pusher_should_stall(NV2AState *d)
{
    uint32_t push0 = d->pfifo.regs[NV_PFIFO_CACHE1_PUSH0];
    uint32_t dma_push = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUSH];
    uint32_t dma_state = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_STATE];

    return !(push0 & NV_PFIFO_CACHE1_PUSH0_ACCESS) ||
           !(dma_push & NV_PFIFO_CACHE1_DMA_PUSH_ACCESS) ||
           (dma_push & NV_PFIFO_CACHE1_DMA_PUSH_STATUS) ||
           (dma_state & NV_PFIFO_CACHE1_DMA_STATE_ERROR) ||
           (d->pfifo.pending_interrupts & NV_PFIFO_INTR_0_CACHE_ERROR) ||
           !can_fifo_access(d) ||
           qatomic_read(&d->pgraph.waiting_for_nop);
}

static bool pfifo_dma_target_valid(uint32_t target, uint32_t put, hwaddr len)
{
    /* A jump to PUT may stop at the byte just past the DMA object. */
    return !(target & 3) && target <= len &&
           (target == put || len - target >= sizeof(uint32_t));
}

static void pfifo_run_pusher(NV2AState *d)
{
    uint32_t *push1 = &d->pfifo.regs[NV_PFIFO_CACHE1_PUSH1];
    uint32_t *dma_subroutine = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_SUBROUTINE];
    uint32_t *dma_state = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_STATE];
    uint32_t *dma_push = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUSH];
    uint32_t *dma_get = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET];
    uint32_t *dma_put = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT];
    uint32_t *dma_dcount = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_DCOUNT];
    uint32_t *status = &d->pfifo.regs[NV_PFIFO_CACHE1_STATUS];

    if (pfifo_pusher_should_stall(d)) {
        return;
    }

    // TODO: should we become busy here??
    // NV_PFIFO_CACHE1_DMA_PUSH_STATE _BUSY

    unsigned int channel_id = GET_MASK(*push1,
                                       NV_PFIFO_CACHE1_PUSH1_CHID);


    /* Channel running DMA mode */
    uint32_t channel_modes = d->pfifo.regs[NV_PFIFO_MODE];
    assert(channel_modes & (1u << channel_id));

    assert(GET_MASK(*push1, NV_PFIFO_CACHE1_PUSH1_MODE)
            == NV_PFIFO_CACHE1_PUSH1_MODE_DMA);

    hwaddr dma_instance =
        GET_MASK(d->pfifo.regs[NV_PFIFO_CACHE1_DMA_INSTANCE],
                 NV_PFIFO_CACHE1_DMA_INSTANCE_ADDRESS) << 4;

    DMAObject dma = nv_dma_load(d, dma_instance);
    /* Apply the same unified-memory alias as nv_dma_map. The limit is inclusive. */
    hwaddr dma_base = dma.address & 0x07FFFFFFu;
    hwaddr vram_size = memory_region_size(d->vram);
    hwaddr dma_len = dma_base < vram_size ?
        MIN(dma.limit + 1, vram_size - dma_base) : 0;
    pfifo_trace(d, "DMA channel=%u instance=%05" HWADDR_PRIx
                " base=%08" HWADDR_PRIx " bytes=%08" HWADDR_PRIx "\n",
                channel_id, dma_instance, dma_base, dma_len);
    uint32_t dma_generation = d->pfifo.dma_generation;
    uint32_t fault_target = *dma_get;
    uint32_t packet_data[0x7ff];

    while (!pfifo_pusher_should_stall(d)) {
        uint32_t dma_get_v = *dma_get;
        uint32_t dma_put_v = *dma_put;
        uint32_t subroutine_state =
            GET_MASK(*dma_subroutine, NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE);
        bool wrapped_tail = d->pfifo.dma_tail_active && !subroutine_state;
        if (dma_get_v == dma_put_v && !wrapped_tail) {
            break;
        }
        fault_target = dma_get_v;

        /* GET can be ahead of PUT at a ring wrap or in a subroutine. */
        hwaddr bytes_available = dma_get_v < dma_len ? dma_len - dma_get_v : 0;
        if (!wrapped_tail && dma_get_v < dma_put_v) {
            bytes_available = MIN(bytes_available, dma_put_v - dma_get_v);
        }
        const uint8_t *source = NULL;
        if (d->pfifo.dma_tail_active && dma_get_v >= d->pfifo.dma_tail_start &&
            dma_get_v < d->pfifo.dma_tail_end) {
            bytes_available = MIN(bytes_available, d->pfifo.dma_tail_end - dma_get_v);
            source = d->pfifo.dma_tail + (dma_get_v - d->pfifo.dma_tail_start);
        } else if (bytes_available) {
            source = d->vram_ptr + dma_base + dma_get_v;
        }
        size_t num_words_available = bytes_available / sizeof(uint32_t);
        if (!num_words_available || ((dma_put_v | dma_get_v) & 3)) {
            SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                     NV_PFIFO_CACHE1_DMA_STATE_ERROR_PROTECTION);
            break;
        }

        uint32_t word = ldl_le_p(source);
        dma_get_v += 4;

        uint32_t method_type =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE);
        uint32_t method_subchannel =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_SUBCHANNEL);
        uint32_t method =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD) << 2;
        uint32_t method_count =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_COUNT);

        if (method_count) {
            /* data word of methods command */
            d->pfifo.regs[NV_PFIFO_CACHE1_DMA_DATA_SHADOW] = word;

            assert((method & 3) == 0);
            uint32_t method_entry = 0;
            SET_MASK(method_entry, NV_PFIFO_CACHE1_METHOD_ADDRESS, method >> 2);
            SET_MASK(method_entry, NV_PFIFO_CACHE1_METHOD_TYPE, method_type);
            SET_MASK(method_entry, NV_PFIFO_CACHE1_METHOD_SUBCHANNEL,
                     method_subchannel);

            *status &= ~NV_PFIFO_CACHE1_STATUS_LOW_MARK;

            pfifo_trace(d, "dispatch get=%08x put=%08x state=%08x word=%08x\n",
                        *dma_get, dma_put_v, *dma_state, word);
            size_t packet_words = MIN(method_count, num_words_available);
            /*
             * With a wrapped PUT or an active subroutine, the DMA object's
             * end is only a memory limit. It does not identify the end of
             * submitted packets. Let the pusher decode every next header
             * in those regions so it follows jumps and returns itself.
             */
            size_t lookahead_words = (!wrapped_tail && *dma_get < dma_put_v &&
                                      !subroutine_state) ?
                MIN(num_words_available, MAX(packet_words, 7)) : packet_words;
            /* The renderer drops the FIFO lock while executing methods. */
            memcpy(packet_data, source, lookahead_words * sizeof(uint32_t));
            stl_le_p(packet_data, word);
            ssize_t num_words_processed =
                pfifo_run_puller(d, method_entry, word, packet_data,
                                 packet_words, lookahead_words);
            /* The puller drops the lock while executing PGRAPH methods.
             * A guest write may have replaced this DMA context since then. */
            if (dma_generation != d->pfifo.dma_generation) {
                pfifo_trace(d, "DMA context changed get=%08x state=%08x\n",
                            *dma_get, *dma_state);
                return;
            }
            if (num_words_processed == -EINVAL) {
                pfifo_trace(d, "invalid pull method=%04x subchannel=%u "
                            "word=%08x\n", method, method_subchannel, word);
                *status |= NV_PFIFO_CACHE1_STATUS_LOW_MARK;
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                         NV_PFIFO_CACHE1_DMA_STATE_ERROR_NON_CACHE);
                break;
            }
            if (num_words_processed < 0) {
                pfifo_trace(d, "pull stalled get=%08x put=%08x method=%04x "
                            "word=%08x\n", *dma_get, dma_put_v, method, word);
                break;
            }
            if (d->pfifo.trace_file) {
                pfifo_trace(d, "retire get=%08x put=%08x state=%08x words=%zd\n",
                            *dma_get, dma_put_v, *dma_state, num_words_processed);
                size_t words = MIN((size_t)num_words_processed,
                                   num_words_available);
                for (size_t i = 1; i < words; i++) {
                    pfifo_trace(d, "  word[%zu]=%08x\n", i,
                                ldl_le_p(packet_data + i));
                }
            }
            *status |= NV_PFIFO_CACHE1_STATUS_LOW_MARK;

            dma_get_v += (num_words_processed-1)*4;

            if (method_type == NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE_INC) {
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD,
                         (method + 4*num_words_processed) >> 2);
            }
            SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_COUNT,
                     method_count - MIN(method_count, num_words_processed));

            (*dma_dcount) += num_words_processed;
        } else {
            /* no command active - this is the first word of a new one */
            pfifo_trace(d, "packet get=%08x put=%08x word=%08x sub=%08x\n",
                        *dma_get, dma_put_v, word, *dma_subroutine);
            d->pfifo.regs[NV_PFIFO_CACHE1_DMA_RSVD_SHADOW] = word;
            unsigned int i = d->pfifo.dma_command_count++ %
                             ARRAY_SIZE(d->pfifo.dma_commands);
            d->pfifo.dma_commands[i] = (PFIFODmaHistory) {
                .get = *dma_get,
                .put = dma_put_v,
                .key = word,
                .value = *dma_subroutine,
            };
            bool branch = true;
            uint32_t next_subroutine = *dma_subroutine;

            /* match all forms */
            if ((word & 0xe0000003) == 0x20000000) {
                /* old jump */
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET_JMP_SHADOW] =
                    dma_get_v;
                dma_get_v = word & 0x1fffffff;
                NV2A_DPRINTF("pb OLD_JMP 0x%x\n", dma_get_v);
            } else if ((word & 3) == 1) {
                /* jump */
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET_JMP_SHADOW] =
                    dma_get_v;
                dma_get_v = word & 0xfffffffc;
                NV2A_DPRINTF("pb JMP 0x%x\n", dma_get_v);
            } else if ((word & 3) == 2) {
                /* call */
                if (subroutine_state) {
                    SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                             NV_PFIFO_CACHE1_DMA_STATE_ERROR_CALL);
                    break;
                } else {
                    next_subroutine = dma_get_v;
                    SET_MASK(next_subroutine,
                             NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE, 1);
                    dma_get_v = word & 0xfffffffc;
                    NV2A_DPRINTF("pb CALL 0x%x\n", dma_get_v);
                }
            } else if (word == 0x00020000) {
                /* return */
                if (!subroutine_state) {
                    SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                             NV_PFIFO_CACHE1_DMA_STATE_ERROR_RETURN);
                    break;
                } else {
                    dma_get_v = *dma_subroutine & 0xfffffffc;
                    SET_MASK(next_subroutine,
                             NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE, 0);
                    NV2A_DPRINTF("pb RET 0x%x\n", dma_get_v);
                }
            } else if ((word & 0xe0030003) == 0) {
                /* increasing methods */
                branch = false;
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD,
                         (word & 0x1fff) >> 2 );
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_SUBCHANNEL,
                         (word >> 13) & 7);
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_COUNT,
                         (word >> 18) & 0x7ff);
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE,
                         NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE_INC);
                *dma_dcount = 0;
            } else if ((word & 0xe0030003) == 0x40000000) {
                /* non-increasing methods */
                branch = false;
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD,
                         (word & 0x1fff) >> 2 );
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_SUBCHANNEL,
                         (word >> 13) & 7);
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_COUNT,
                         (word >> 18) & 0x7ff);
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE,
                         NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE_NON_INC);
                *dma_dcount = 0;
            } else {
                NV2A_DPRINTF("pb reserved cmd 0x%x - 0x%x\n",
                             dma_get_v, word);
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                         NV_PFIFO_CACHE1_DMA_STATE_ERROR_RESERVED_CMD);
                break;
            }

            /* Keep GET at the offending instruction until the branch can
             * commit. An ISR can then skip the word or repair the packet. */
            if (branch) {
                pfifo_trace(d, "branch get=%08x target=%08x\n",
                            *dma_get, dma_get_v);
                if (!pfifo_dma_target_valid(dma_get_v, dma_put_v, dma_len)) {
                    fault_target = dma_get_v;
                    SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                             NV_PFIFO_CACHE1_DMA_STATE_ERROR_PROTECTION);
                    break;
                }
                *dma_subroutine = next_subroutine;
                if (wrapped_tail &&
                    !(next_subroutine & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE) &&
                    dma_get_v < d->pfifo.dma_tail_start &&
                    dma_get_v <= d->pfifo.dma_tail_head_put) {
                    d->pfifo.dma_tail_active = false;
                }
            }
        }

        *dma_get = dma_get_v;
    }

    uint32_t error = GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR);
    if (error) {
        pfifo_trace(d, "fault error=%u get=%08x put=%08x target=%08x "
                    "state=%08x\n", error, *dma_get, *dma_put, fault_target,
                    *dma_state);
        pfifo_trace_flush(d);
        if (d->pfifo.dma_errors_logged < 8) {
            fprintf(stderr, "NV2A: PFIFO DMA pusher error=%u channel=%u "
                    "get=%08x put=%08x fault-target=%08x instance=%05" HWADDR_PRIx
                    " base=%08" HWADDR_PRIx " limit=%08" HWADDR_PRIx
                    " mapped-bytes=%08" HWADDR_PRIx " target=%u "
                    "state=%08x subroutine=%08x last-command=%08x "
                    "last-data=%08x jump-return=%08x\n",
                    error, channel_id, *dma_get, *dma_put, fault_target,
                    dma_instance,
                    dma.address, dma.limit, dma_len, dma.dma_target, *dma_state,
                    *dma_subroutine,
                    d->pfifo.regs[NV_PFIFO_CACHE1_DMA_RSVD_SHADOW],
                    d->pfifo.regs[NV_PFIFO_CACHE1_DMA_DATA_SHADOW],
                    d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET_JMP_SHADOW]);
            if (d->pfifo.dma_errors_logged++ < 2) {
                pfifo_log_dma_history(d);
            }
        }
        SET_MASK(*dma_push, NV_PFIFO_CACHE1_DMA_PUSH_STATUS, 1); /* suspended */
        pfifo_raise_irq(d, NV_PFIFO_INTR_0_DMA_PUSHER);
    }
}

void *pfifo_thread(void *arg)
{
    NV2AState *d = (NV2AState *)arg;

    pgraph_init_thread(d);

    rcu_register_thread();

    qemu_mutex_lock(&d->pfifo.lock);
    while (true) {
        d->pfifo.fifo_kick = false;

        pgraph_process_pending(d);

        if (!d->pfifo.halt) {
            pfifo_run_pusher(d);
        }

        pgraph_process_pending_reports(d);

        pfifo_trace_flush(d);
        if (!d->pfifo.fifo_kick) {
            qemu_cond_broadcast(&d->pfifo.fifo_idle_cond);

            // Both the pusher and puller are waiting for some action
            qemu_cond_wait(&d->pfifo.fifo_cond, &d->pfifo.lock);
        }

        if (d->exiting) {
            break;
        }
    }
    qemu_mutex_unlock(&d->pfifo.lock);

    rcu_unregister_thread();

    return NULL;
}

static uint32_t ramht_hash(uint32_t handle, unsigned int bits,
                           unsigned int channel_id)
{
    uint32_t hash = 0;
    while (handle) {
        hash ^= handle & ((1u << bits) - 1);
        handle >>= bits;
    }

    return hash ^ (channel_id << (bits - 4));
}


static bool ramht_lookup(NV2AState *d, uint32_t handle, RAMHTEntry *entry)
{
    uint32_t ramht = d->pfifo.regs[NV_PFIFO_RAMHT];
    uint32_t ramht_size = 4096u << GET_MASK(ramht, NV_PFIFO_RAMHT_SIZE);
    hwaddr ramht_address =
        GET_MASK(ramht, NV_PFIFO_RAMHT_BASE_ADDRESS) << 12;
    if (ramht_address + ramht_size > memory_region_size(&d->ramin)) {
        return false;
    }

    unsigned int channel_id = GET_MASK(d->pfifo.regs[NV_PFIFO_CACHE1_PUSH1],
                                       NV_PFIFO_CACHE1_PUSH1_CHID);
    unsigned int slots = ramht_size / 8;
    unsigned int slot_mask = slots - 1;
    unsigned int hash = ramht_hash(handle, ctz32(ramht_size) - 1, channel_id);
    const uint8_t *table = d->ramin_ptr + ramht_address;

    /*
     * Try the hash slot first. The hash calculation and collision search
     * limits are not verified for every NV2A table size. If the slot misses,
     * search within the table for a valid entry for this handle and channel.
     */
    for (unsigned int probe = 0; probe < slots; probe++) {
        unsigned int slot = (hash + probe) & slot_mask;
        const uint8_t *words = table + slot * 8;
        uint32_t context = ldl_le_p(words + 4);
        if (!(context & NV_RAMHT_STATUS) ||
            GET_MASK(context, NV_RAMHT_CHID) != channel_id ||
            ldl_le_p(words) != handle) {
            continue;
        }
        *entry = (RAMHTEntry) {
            .instance = GET_MASK(context, NV_RAMHT_INSTANCE) << 4,
            .engine = GET_MASK(context, NV_RAMHT_ENGINE),
            .channel_id = channel_id,
        };
        return true;
    }
    return false;
}
