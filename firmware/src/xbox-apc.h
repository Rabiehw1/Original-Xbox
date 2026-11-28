/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_APC_H
#define FW_XBOX_APC_H
#include <stdbool.h>
#include <stdint.h>

#define XBOX_STATUS_USER_APC 0xc0u
typedef void (__attribute__((stdcall)) *xbox_apc_fn)(void *, void *, void *);

/* Pending, block and enqueue must be called with interrupts disabled. */
bool xbox_apc_pending(void);
int xbox_apc_block(const void *object, uint32_t timeout, bool alertable);
void xbox_apc_deliver(void);
void xbox_apc_clear(unsigned task);
bool xbox_apc_enqueue(unsigned task, xbox_apc_fn routine, void *a, void *b, void *c);
uint32_t xbox_apc_export(uint32_t ordinal);
#endif
