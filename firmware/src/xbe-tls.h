/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBE_TLS_H
#define FW_XBE_TLS_H

#include "xbe.h"

struct xbe_tls {
    void *allocation;
    uint32_t pages;
    uint32_t selector;
    void *stack_top;            /* initial stack pointer, below the TLS vector */
};

enum xbe_result xbe_tls_prepare(struct xbe_tls *thread, uint32_t base,
                               uint32_t image_size, uint32_t directory,
                               void *stack, void *top, unsigned slot, uint32_t minimum);
void xbe_tls_release(struct xbe_tls *thread);

#endif
