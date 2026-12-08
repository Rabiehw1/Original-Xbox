/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_THREAD_H
#define FW_XBOX_THREAD_H
#include <stdbool.h>
#include <stdint.h>

struct xbe_tls;
void xbox_threads_begin(uint32_t base, uint32_t size, uint32_t tls,
                        struct xbe_tls *initial, uint32_t entry);
uint32_t xbox_threads_run(uint32_t entry, void *top, uint32_t fs);
void xbox_threads_finish(uint32_t exit_status, void *stack, uint32_t pages);
void xbox_threads_request_reboot(void);
struct isr_frame;
bool xbox_threads_reboot_checkpoint(unsigned task, struct isr_frame *frame,
                                    bool waiting);
void xbox_threads_check_reboot(void);
/* Call with interrupts disabled. */
bool xbox_thread_suspended(unsigned task);
void xbox_threads_check_suspend(void);
bool xbox_thread_close(uint32_t handle, uint32_t *status);
uint32_t xbox_thread_reference(uint32_t handle, void *type, void **object);
void xbox_thread_dereference(void *object);
uint32_t xbox_thread_export(uint32_t ordinal);
/* Crash report: the title's threads and their states. */
void xbox_threads_report(void);

/* NtQueueApcThread: queue a user APC for a thread handle (or
 * NtCurrentThread()). */
uint32_t xbox_thread_queue_apc(uint32_t handle, uint32_t routine, uint32_t a1,
                               uint32_t a2, uint32_t a3);
/* Alertable sleep for KeDelayExecutionThread: STATUS_USER_APC if APCs ran. */
uint32_t xbox_thread_alertable_sleep(uint32_t ms);

/* Complete an overlapped I/O request: set its event, queue its APC. */
void xbox_io_completed(uint32_t event, uint32_t apc, uint32_t apc_context,
                       void *iosb);

#endif
