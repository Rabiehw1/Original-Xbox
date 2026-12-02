/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_SYNC_H
#define FW_XBOX_SYNC_H

#include <stdbool.h>
#include <stdint.h>

bool xbox_sync_close(uint32_t handle, uint32_t *status);
uint32_t xbox_sync_take_wait_flags(uint32_t flags);
bool xbox_sync_wait_ready(uint32_t handle, bool *ready);
bool xbox_sync_wait(uint32_t handle, uint32_t timeout, uint32_t *status);
void xbox_sync_thread_exit(void);
void xbox_sync_finish(void);
uint32_t xbox_sync_export(uint32_t ordinal);
/* Nonblocking critical-section operation for the trace entry, IRQs off. */
bool xbox_sync_try_fast_lock(uint32_t ordinal, void *section);

uint32_t xbox_sync_set_event(uint32_t handle);
/* Signal an event, semaphore (by one) or mutant handle. */
uint32_t xbox_sync_signal(uint32_t handle);
/* NtDuplicateObject: one more open of the same handle. False if not ours. */
bool xbox_sync_duplicate(uint32_t handle);
/* The object a waiter on the handle blocks on (wait trace). */
const void *xbox_sync_wait_key(uint32_t handle);

#endif
