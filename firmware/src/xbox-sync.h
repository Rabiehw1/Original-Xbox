/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_SYNC_H
#define FW_XBOX_SYNC_H

#include <stdbool.h>
#include <stdint.h>

bool xbox_sync_close(uint32_t handle, uint32_t *status);
bool xbox_sync_wait(uint32_t handle, uint32_t timeout, bool alertable, uint32_t *status);
bool xbox_sync_event_valid(uint32_t handle);
uint32_t xbox_sync_signal_handle(uint32_t handle);
void xbox_sync_thread_exit(void);
void xbox_sync_finish(void);
uint32_t xbox_sync_export(uint32_t ordinal);

#endif
