/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_THREAD_H
#define FW_XBOX_THREAD_H
#include <stdbool.h>
#include <stdint.h>

void xbox_threads_begin(uint32_t base, uint32_t size, uint32_t tls);
uint32_t xbox_threads_run(uint32_t entry, void *top, uint32_t fs);
void xbox_threads_finish(void);
bool xbox_thread_close(uint32_t handle, uint32_t *status);
unsigned xbox_thread_apc_target(uint32_t handle);
uint32_t xbox_thread_export(uint32_t ordinal);

#endif
