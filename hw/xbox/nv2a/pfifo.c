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
    uint32_t handle;
    hwaddr instance;
    enum FIFOEngine engine;
    unsigned int channel_id : 5;
    bool valid;
} RAMHTEntry;

static bool pfifo_run_pusher(NV2AState *d);
static uint32_t ramht_hash(NV2AState *d, uint32_t handle);
static RAMHTEntry ramht_lookup(NV2AState *d, uint32_t handle);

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

static void pfifo_trace_account(NV2AState *d, int count);

/* trace_lock serialises the trace file; register reads arrive without the
 * FIFO lock. */
G_GNUC_PRINTF(2, 3)
static void pfifo_trace(NV2AState *d, const char *format, ...)
{
    FILE *file = d->pfifo.trace_file;
    if (!file) {
        return;
    }
    qemu_rec_mutex_lock(&d->pfifo.trace_lock);
    file = d->pfifo.trace_file;
    if (!file) {
        qemu_rec_mutex_unlock(&d->pfifo.trace_lock);
        return;
    }
    va_list args;
    va_start(args, format);
    int count = vfprintf(file, format, args);
    va_end(args);
    qemu_rec_mutex_unlock(&d->pfifo.trace_lock);
    pfifo_trace_account(d, count);
}

static void pfifo_trace_account(NV2AState *d, int count)
{
    qemu_rec_mutex_lock(&d->pfifo.trace_lock);
    FILE *file = d->pfifo.trace_file;
    if (!file) {
        qemu_rec_mutex_unlock(&d->pfifo.trace_lock);
        return;
    }
    if (count < 0) {
        fprintf(stderr, "NV2A: could not write GPU trace: %s\n",
                strerror(errno));
        pfifo_trace_close(d);
        qemu_rec_mutex_unlock(&d->pfifo.trace_lock);
        return;
    }
    d->pfifo.trace_bytes += count;
    /* Flush at least once a second, so a log uploaded while the guest is
     * stuck shows the latest lines. */
    int64_t now = g_get_monotonic_time();
    if (now - d->pfifo.trace_flushed_us > G_USEC_PER_SEC) {
        d->pfifo.trace_flushed_us = now;
        fflush(file);
    }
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
    qemu_rec_mutex_unlock(&d->pfifo.trace_lock);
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
    pfifo_trace(d, "%s addr=%05" HWADDR_PRIx " size=%u value=%08" PRIx64
                " get=%08x put=%08x\n", block, addr, size, value,
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET],
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT]);
}

/* Guests poll these registers; repeats of one value are counted, not
 * written out line by line. */
static void pfifo_trace_read_flush(NV2AState *d)
{
    for (unsigned i = 0; i < ARRAY_SIZE(d->pfifo.trace_reads); i++) {
        if (d->pfifo.trace_reads[i].repeats > 1) {
            pfifo_trace(d, "  %s read addr=%05x value=%08x repeated %u times\n",
                        d->pfifo.trace_reads[i].block,
                        (uint32_t)(d->pfifo.trace_reads[i].key >> 32),
                        (uint32_t)d->pfifo.trace_reads[i].key,
                        d->pfifo.trace_reads[i].repeats);
        }
        d->pfifo.trace_reads[i].repeats = 0;
    }
}

/*
 * Register reads. A guest that polls (one register, or a few in a loop)
 * is written out once per register and value; repeats are counted and
 * reported when the pattern changes, and every 4096 repeats while it
 * lasts, so a stuck poll shows up in the trace.
 */
void pfifo_trace_read(NV2AState *d, const char *block, hwaddr addr,
                      uint64_t value, unsigned int size)
{
    if (!d->pfifo.trace_file) {
        return;
    }
    qemu_rec_mutex_lock(&d->pfifo.trace_lock);
    uint64_t key = ((uint64_t)addr << 32) | (uint32_t)value;
    unsigned free = ARRAY_SIZE(d->pfifo.trace_reads);
    for (unsigned i = 0; i < ARRAY_SIZE(d->pfifo.trace_reads); i++) {
        typeof(d->pfifo.trace_reads[0]) *r = &d->pfifo.trace_reads[i];
        if (r->repeats && r->key == key && r->block == block) {
            if (++r->repeats % 4096 == 0) {
                pfifo_trace(d, "  %s read addr=%05x value=%08x repeated %u "
                            "times so far\n", block, (uint32_t)addr,
                            (uint32_t)value, r->repeats);
            }
            qemu_rec_mutex_unlock(&d->pfifo.trace_lock);
            return;
        }
        if (!r->repeats && free == ARRAY_SIZE(d->pfifo.trace_reads)) {
            free = i;
        }
    }
    if (free == ARRAY_SIZE(d->pfifo.trace_reads)) {
        pfifo_trace_read_flush(d);
        free = 0;
    }
    d->pfifo.trace_reads[free].key = key;
    d->pfifo.trace_reads[free].block = block;
    d->pfifo.trace_reads[free].repeats = 1;
    pfifo_trace(d, "%s read addr=%05" HWADDR_PRIx " size=%u value=%08" PRIx64
                " get=%08x put=%08x\n", block, addr, size, value,
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET],
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT]);
    qemu_rec_mutex_unlock(&d->pfifo.trace_lock);
}

void nv2a_trace_reg_read(const char *block, hwaddr addr, unsigned int size,
                         uint64_t value)
{
    if (g_nv2a && g_nv2a->pfifo.trace_file) {
        pfifo_trace_read(g_nv2a, block, addr, value, size);
    }
}

/*
 * Diagnostics only: remember recent DMA cursor writes and command words, so
 * a pusher error can report how the guest and the pusher got there.
 * Caller holds the PFIFO lock. USER and CACHE1 alias the DMA cursors.
 */
void pfifo_write_dma_reg(NV2AState *d, uint32_t reg, uint32_t value)
{
    if (reg == NV_PFIFO_CACHE1_DMA_PUT || reg == NV_PFIFO_CACHE1_DMA_GET) {
        unsigned int i = d->pfifo.dma_write_count++ %
                         ARRAY_SIZE(d->pfifo.dma_writes);
        d->pfifo.dma_writes[i] = (PFIFODmaHistory) {
            .get = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET],
            .put = d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT],
            .key = reg,
            .value = value,
        };
        if (reg == NV_PFIFO_CACHE1_DMA_PUT &&
            value < d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT]) {
            d->pfifo.dma_last_rewind = d->pfifo.dma_writes[i];
        }
    }
    if (reg == NV_PFIFO_CACHE1_DMA_GET) {
        qatomic_set(&d->pfifo.regs[reg], value);
    } else {
        d->pfifo.regs[reg] = value;
    }
}

static void pfifo_log_dma_history(NV2AState *d)
{
    const PFIFODmaHistory *rewind = &d->pfifo.dma_last_rewind;
    if (rewind->key) {
        fprintf(stderr, "NV2A: PFIFO last backward PUT old-put=%08x "
                "new-put=%08x get=%08x\n", rewind->put, rewind->value,
                rewind->get);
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

/* A driver can acknowledge and retry a bad channel thousands of times a
 * second. Preserve the first history for each error and count repeat reports. */
static void pfifo_report_error(NV2AState *d, uint32_t error,
                               const DMAObject *dma, hwaddr dma_size)
{
    uint32_t *regs = d->pfifo.regs;
    int64_t now = g_get_monotonic_time();
    if (now >= d->pfifo.dma_error_log_until) {
        if (d->pfifo.dma_suppressed_errors) {
            fprintf(stderr, "NV2A: PFIFO suppressed %" PRIu64 " repeated DMA errors\n",
                    d->pfifo.dma_suppressed_errors);
        }
        d->pfifo.dma_error_log_until = now + 5 * G_USEC_PER_SEC;
        d->pfifo.dma_suppressed_errors = 0;
        d->pfifo.dma_logged_errors = 0;
    }
    if (d->pfifo.dma_logged_errors & (1u << error)) {
        d->pfifo.dma_suppressed_errors++;
        return;
    }
    d->pfifo.dma_logged_errors |= 1u << error;
    pfifo_trace(d, "fault %u get=%08x put=%08x state=%08x\n", error,
                regs[NV_PFIFO_CACHE1_DMA_GET], regs[NV_PFIFO_CACHE1_DMA_PUT],
                regs[NV_PFIFO_CACHE1_DMA_STATE]);
    pfifo_trace_flush(d);
    if (error == NV_PFIFO_CACHE1_DMA_STATE_ERROR_PROTECTION) {
        fprintf(stderr, "NV2A: PFIFO DMA base=%08" HWADDR_PRIx
                " limit=%08" HWADDR_PRIx " mapped=%" HWADDR_PRIu "\n",
                dma->address, dma->limit, dma_size);
    }
    fprintf(stderr, "NV2A: PFIFO DMA state error get=%08x put=%08x state=%08x "
            "subroutine=%08x last-command=%08x last-data=%08x "
            "jump-return=%08x\n", regs[NV_PFIFO_CACHE1_DMA_GET],
            regs[NV_PFIFO_CACHE1_DMA_PUT], regs[NV_PFIFO_CACHE1_DMA_STATE],
            regs[NV_PFIFO_CACHE1_DMA_SUBROUTINE],
            regs[NV_PFIFO_CACHE1_DMA_RSVD_SHADOW],
            regs[NV_PFIFO_CACHE1_DMA_DATA_SHADOW],
            regs[NV_PFIFO_CACHE1_DMA_GET_JMP_SHADOW]);
    pfifo_log_dma_history(d);
    fflush(stderr);
}


/* PFIFO - MMIO and DMA FIFO submission to PGRAPH and VPE */
uint64_t pfifo_read(void *opaque, hwaddr addr, unsigned int size)
{
    NV2AState *d = (NV2AState *)opaque;

    if (addr == NV_PFIFO_CACHE1_DMA_GET) {
        uint32_t get = qatomic_read(&d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET]);
        nv2a_reg_log_read(NV_PFIFO, addr, size, get);
        return get;
    }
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
    pfifo_trace_mmio(d, "PFIFO write", addr, val, size);

    switch (addr) {
    case NV_PFIFO_INTR_0:
        d->pfifo.pending_interrupts &= ~val;
        nv2a_update_irq(d);
        break;
    case NV_PFIFO_INTR_EN_0:
        d->pfifo.enabled_interrupts = val;
        nv2a_update_irq(d);
        break;
    case NV_PFIFO_CACHE1_DMA_GET:
    case NV_PFIFO_CACHE1_DMA_PUT:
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

    if (method == 0) {
        RAMHTEntry entry = ramht_lookup(d, parameter);
        assert(entry.valid);
        // assert(entry.channel_id == state->channel_id);
        assert(entry.engine == ENGINE_GRAPHICS);

        /* the engine is bound to the subchannel */
        assert(subchannel < 8);
        SET_MASK(*engine_reg, 3 << (4*subchannel), entry.engine);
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

        /* methods that take objects.
         * TODO: Check this range is correct for the nv2a */
        if (method >= 0x180 && method < 0x200) {
            //bql_lock();
            RAMHTEntry entry = ramht_lookup(d, parameter);
            assert(entry.valid);
            // assert(entry.channel_id == state->channel_id);
            parameter = entry.instance;
            //bql_unlock();
        }

        enum FIFOEngine engine = GET_MASK(*engine_reg, 3 << (4*subchannel));
        assert(engine == ENGINE_GRAPHICS);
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
        assert(!"Unrecognized pfifo puller method");
    }

    if (num_proc > 0) {
        *status |= NV_PFIFO_CACHE1_STATUS_LOW_MARK;
    }

    return num_proc;
}

static bool pfifo_pusher_should_stall(NV2AState *d)
{
    return !can_fifo_access(d) ||
           qatomic_read(&d->pgraph.waiting_for_nop);
}

/* PUT can be behind GET while following a jump or a subroutine. Even then,
 * the puller's forward lookahead ends at the last complete mapped word. */
static size_t pfifo_available_words(uint32_t get, uint32_t put, hwaddr dma_size)
{
    if (((get | put) & 3) || get >= dma_size) {
        return 0;
    }
    return MIN((uint32_t)(put - get), dma_size - get) / sizeof(uint32_t);
}

static bool pfifo_run_pusher(NV2AState *d)
{
    /* Windows validation only: model limited command fetch throughput and
     * let the guest observe intermediate progress between GPU batches. */
    size_t words_left = 3000;
    uint32_t *push0 = &d->pfifo.regs[NV_PFIFO_CACHE1_PUSH0];
    uint32_t *push1 = &d->pfifo.regs[NV_PFIFO_CACHE1_PUSH1];
    uint32_t *dma_subroutine = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_SUBROUTINE];
    uint32_t *dma_state = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_STATE];
    uint32_t *dma_push = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUSH];
    uint32_t *dma_get = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET];
    uint32_t *dma_put = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_PUT];
    uint32_t *dma_dcount = &d->pfifo.regs[NV_PFIFO_CACHE1_DMA_DCOUNT];
    uint32_t *status = &d->pfifo.regs[NV_PFIFO_CACHE1_STATUS];

    if (!GET_MASK(*push0, NV_PFIFO_CACHE1_PUSH0_ACCESS) ||
        !GET_MASK(*dma_push, NV_PFIFO_CACHE1_DMA_PUSH_ACCESS) ||
        GET_MASK(*dma_push, NV_PFIFO_CACHE1_DMA_PUSH_STATUS)) {
        return false;
    }

    // TODO: should we become busy here??
    // NV_PFIFO_CACHE1_DMA_PUSH_STATE _BUSY

    unsigned int channel_id = GET_MASK(*push1,
                                       NV_PFIFO_CACHE1_PUSH1_CHID);


    /* Channel running DMA mode */
    uint32_t channel_modes = d->pfifo.regs[NV_PFIFO_MODE];
    assert(channel_modes & (1 << channel_id));

    assert(GET_MASK(*push1, NV_PFIFO_CACHE1_PUSH1_MODE)
            == NV_PFIFO_CACHE1_PUSH1_MODE_DMA);

    /* We're running so there should be no pending errors... */
    assert(GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR)
            == NV_PFIFO_CACHE1_DMA_STATE_ERROR_NONE);

    hwaddr dma_instance =
        GET_MASK(d->pfifo.regs[NV_PFIFO_CACHE1_DMA_INSTANCE],
                 NV_PFIFO_CACHE1_DMA_INSTANCE_ADDRESS) << 4;

    DMAObject dma = nv_dma_resolve(d, dma_instance);
    hwaddr vram_size = memory_region_size(d->vram);
    hwaddr dma_size = dma.address < vram_size ?
        MIN(dma.limit + 1, vram_size - dma.address) : 0;

    while (words_left && !pfifo_pusher_should_stall(d)) {
        uint32_t dma_get_v = *dma_get;
        uint32_t dma_put_v = *dma_put;
        if (dma_get_v == dma_put_v) break;
        size_t num_words_available =
            pfifo_available_words(dma_get_v, dma_put_v, dma_size);
        if (!num_words_available) {
            SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                     NV_PFIFO_CACHE1_DMA_STATE_ERROR_PROTECTION);
            break;
        }

        uint32_t *word_ptr = (uint32_t *)(d->vram_ptr + dma.address + dma_get_v);
        uint32_t word = ldl_le_p(word_ptr);
        dma_get_v += 4;
        size_t consumed = 1;

        uint32_t method_type =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE);
        uint32_t method_subchannel =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_SUBCHANNEL);
        uint32_t method =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD) << 2;
        uint32_t method_count =
            GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_COUNT);

        uint32_t subroutine_state =
            GET_MASK(*dma_subroutine, NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE);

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
            ssize_t num_words_processed =
                pfifo_run_puller(d, method_entry, word, word_ptr,
                                 MIN(method_count, MIN(num_words_available, words_left)),
                                 MIN(num_words_available, words_left));
            if (num_words_processed < 0) {
                pfifo_trace(d, "pull stalled get=%08x put=%08x method=%04x "
                            "word=%08x\n", *dma_get, dma_put_v, method, word);
                break;
            }
            if (d->pfifo.trace_file) {
                pfifo_trace(d, "retire get=%08x put=%08x state=%08x words=%zd\n",
                            *dma_get, dma_put_v, *dma_state, num_words_processed);
                for (ssize_t i = 1; i < num_words_processed &&
                                    (size_t)i < num_words_available; i++) {
                    pfifo_trace(d, "  word[%zd]=%08x\n", i,
                                ldl_le_p(word_ptr + i));
                }
            }

            dma_get_v += (num_words_processed-1)*4;
            consumed = num_words_processed;

            if (method_type == NV_PFIFO_CACHE1_DMA_STATE_METHOD_TYPE_INC) {
                SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD,
                         (method + 4*num_words_processed) >> 2);
            }
            SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_METHOD_COUNT,
                     method_count - MIN(method_count, num_words_processed));

            (*dma_dcount) += num_words_processed;
        } else {
            /* no command active - this is the first word of a new one */
            d->pfifo.regs[NV_PFIFO_CACHE1_DMA_RSVD_SHADOW] = word;
            pfifo_trace(d, "packet get=%08x put=%08x word=%08x sub=%08x\n",
                        *dma_get, dma_put_v, word, *dma_subroutine);
            unsigned int history = d->pfifo.dma_command_count++ %
                                   ARRAY_SIZE(d->pfifo.dma_commands);
            d->pfifo.dma_commands[history] = (PFIFODmaHistory) {
                .get = *dma_get,
                .put = dma_put_v,
                .key = word,
                .value = *dma_subroutine,
            };

            /* match all forms */
            if ((word & 0xe0000003) == 0x20000000) {
                /* old jump */
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET_JMP_SHADOW] =
                    dma_get_v;
                dma_get_v = word & 0x1fffffff;
                pfifo_trace(d, "branch get=%08x target=%08x\n", *dma_get,
                            dma_get_v);
                NV2A_DPRINTF("pb OLD_JMP 0x%x\n", dma_get_v);
            } else if ((word & 3) == 1) {
                /* jump */
                d->pfifo.regs[NV_PFIFO_CACHE1_DMA_GET_JMP_SHADOW] =
                    dma_get_v;
                dma_get_v = word & 0xfffffffc;
                pfifo_trace(d, "branch get=%08x target=%08x\n", *dma_get,
                            dma_get_v);
                NV2A_DPRINTF("pb JMP 0x%x\n", dma_get_v);
            } else if ((word & 3) == 2) {
                /* call */
                if (subroutine_state) {
                    SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                             NV_PFIFO_CACHE1_DMA_STATE_ERROR_CALL);
                    break;
                } else {
                    *dma_subroutine = dma_get_v;
                    SET_MASK(*dma_subroutine,
                             NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE, 1);
                    dma_get_v = word & 0xfffffffc;
                    pfifo_trace(d, "branch get=%08x target=%08x call\n",
                                *dma_get, dma_get_v);
                    NV2A_DPRINTF("pb CALL 0x%x\n", dma_get_v);
                }
            } else if (word == 0x00020000) {
                /* return */
                if (!subroutine_state) {
                    SET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR,
                             NV_PFIFO_CACHE1_DMA_STATE_ERROR_RETURN);
                    // break;
                } else {
                    dma_get_v = *dma_subroutine & 0xfffffffc;
                    pfifo_trace(d, "branch get=%08x target=%08x return\n",
                                *dma_get, dma_get_v);
                    SET_MASK(*dma_subroutine,
                             NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE, 0);
                    NV2A_DPRINTF("pb RET 0x%x\n", dma_get_v);
                }
            } else if ((word & 0xe0030003) == 0) {
                /* increasing methods */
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
            }
        }

        /* The guest may poll progress while the pusher holds the FIFO lock. */
        qatomic_set(dma_get, dma_get_v);
        words_left -= MIN(words_left, consumed);

        if (GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR)) {
            break;
        }
    }

    uint32_t error = GET_MASK(*dma_state, NV_PFIFO_CACHE1_DMA_STATE_ERROR);
    if (error) {
        NV2A_DPRINTF("pb error: %d\n", error);
        pfifo_report_error(d, error, &dma, dma_size);
        SET_MASK(*dma_push, NV_PFIFO_CACHE1_DMA_PUSH_STATUS, 1); /* suspended */
        /* MMIO takes the BQL before the FIFO lock. */
        qemu_mutex_unlock(&d->pfifo.lock);
        bql_lock();
        qemu_mutex_lock(&d->pfifo.lock);
        d->pfifo.pending_interrupts |= NV_PFIFO_INTR_0_DMA_PUSHER;
        nv2a_update_irq(d);
        bql_unlock();
    }
    return !error && !words_left && *dma_get != *dma_put;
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

        bool batch_exhausted = !d->pfifo.halt && pfifo_run_pusher(d);
        pgraph_process_pending_reports(d);

        if (batch_exhausted && !d->exiting) {
            qemu_mutex_unlock(&d->pfifo.lock);
            g_usleep(1000);
            qemu_mutex_lock(&d->pfifo.lock);
        } else if (!d->pfifo.fifo_kick && !d->exiting) {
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

static uint32_t ramht_hash(NV2AState *d, uint32_t handle)
{
    unsigned int ramht_size =
        1 << (GET_MASK(d->pfifo.regs[NV_PFIFO_RAMHT], NV_PFIFO_RAMHT_SIZE)+12);

    /* XXX: Think this is different to what nouveau calculates... */
    unsigned int bits = ctz32(ramht_size)-1;

    uint32_t hash = 0;
    while (handle) {
        hash ^= (handle & ((1 << bits) - 1));
        handle >>= bits;
    }

    unsigned int channel_id = GET_MASK(d->pfifo.regs[NV_PFIFO_CACHE1_PUSH1],
                                       NV_PFIFO_CACHE1_PUSH1_CHID);
    hash ^= channel_id << (bits - 4);

    return hash;
}


static RAMHTEntry ramht_lookup(NV2AState *d, uint32_t handle)
{
    hwaddr ramht_size =
        1 << (GET_MASK(d->pfifo.regs[NV_PFIFO_RAMHT], NV_PFIFO_RAMHT_SIZE)+12);

    uint32_t hash = ramht_hash(d, handle);
    assert(hash * 8 < ramht_size);

    hwaddr ramht_address =
        GET_MASK(d->pfifo.regs[NV_PFIFO_RAMHT],
                 NV_PFIFO_RAMHT_BASE_ADDRESS) << 12;

    assert(ramht_address + hash * 8 < memory_region_size(&d->ramin));

    uint8_t *entry_ptr = d->ramin_ptr + ramht_address + hash * 8;

    uint32_t entry_handle = ldl_le_p((uint32_t*)entry_ptr);
    uint32_t entry_context = ldl_le_p((uint32_t*)(entry_ptr + 4));

    return (RAMHTEntry){
        .handle = entry_handle,
        .instance = (entry_context & NV_RAMHT_INSTANCE) << 4,
        .engine = (entry_context & NV_RAMHT_ENGINE) >> 16,
        .channel_id = (entry_context & NV_RAMHT_CHID) >> 24,
        .valid = entry_context & NV_RAMHT_STATUS,
    };
}
