/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_XBOX_NV2A_FLIP_H
#define HW_XBOX_NV2A_FLIP_H

#include "qemu/atomic.h"
#include "qemu/host-utils.h"
#include "hw/xbox/nv2a/nv2a_regs.h"

/*
 * Display interrupts advance READ while the graphics engine owns WRITE.
 * They share one register, so retry an update if the other engine changed
 * any field (including MODULO) since our sample. These counters aren't
 * shader state and must not touch the renderer's dirty bitmap.
 */
static inline void nv2a_flip_set(uint32_t *reg, uint32_t field, uint32_t value)
{
    uint32_t old, next;

    do {
        old = next = qatomic_read(reg);
        SET_MASK(next, field, value);
    } while (qatomic_cmpxchg(reg, old, next) != old);
}

static inline uint32_t nv2a_flip_increment(uint32_t *reg, uint32_t field)
{
    uint32_t old, next, modulo;

    do {
        old = next = qatomic_read(reg);
        modulo = GET_MASK(old, NV_PGRAPH_SURFACE_MODULO_3D);
        if (!modulo) {
            return old;
        }
        SET_MASK(next, field, (GET_MASK(old, field) + 1) % modulo);
    } while (qatomic_cmpxchg(reg, old, next) != old);
    return old;
}

#endif
