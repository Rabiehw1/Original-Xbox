/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_XBOX_CALLTRACE_H
#define FW_XBOX_CALLTRACE_H

#include <stdbool.h>
#include <stdint.h>

/* Reset tracing before binding a new title's imports. */
void xbox_trace_reset(void);
/* The address a title's import should point at: a tracing stub for a
 * function export, or the export itself for data. */
uint32_t xbox_trace_wrap(uint32_t ordinal, uint32_t address);
/* Print the last count kernel calls (at most 512). */
void xbox_trace_dump(unsigned count);
/* One task's recent kernel calls. */
void xbox_trace_dump_task(unsigned task);

/* The title call site of the current task's innermost kernel call, or 0. */
uint32_t xbox_trace_current_caller(void);
/* Identify an immediate dashboard handoff from a startup DVD query. */
void xbox_trace_note_disc_check(void);
bool xbox_trace_disc_check_exit(void);

/* Record a rejected NtWaitForSingleObjectEx handle for the activity report. */
void xbox_trace_invalid_wait(uint32_t handle);
bool xbox_trace_top_level_wait(unsigned task);

struct isr_frame;
/* Timer interrupt hook: sample title code and its active kernel calls. */
void xbox_trace_sample(const struct isr_frame *frame);

/* Report call counts, sampled sites and blocked title calls for this interval. */
void xbox_trace_activity(void);

#endif
