/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_XBOX_OPERAND_TRACE_H
#define HW_XBOX_OPERAND_TRACE_H

/* Include the adjacent regions in case the sampled PC is a loop branch. */
#define XBOX_POLL_PC 0x002c4103u
#define XBOX_POLL_FIRST 0x002c40c0u
#define XBOX_POLL_END 0x002c4180u
#define XBOX_TRACE_STORE (1u << 31)

extern bool xbox_operand_trace_enabled;
void xbox_operand_trace_init(uint64_t ram_bytes);

#endif
