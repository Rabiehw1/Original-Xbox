; SPDX-License-Identifier: GPL-2.0-or-later
;
; Memory profile: this fork's emulator.
;
; The emulator's RAM works from reset, so no DRAM commands are issued.
; This profile exercises everything else in the pre-RAM stage: diagnostics,
; the delay source, the pre-RAM route to the GPU, the read-only memory
; controller snapshot, the register-only RAM tests and the handoff.
; (Spec "Original Xbox cold-boot DDR bring-up", section 5: "Use the
; emulator to check the already-initialized RAM path and firmware handoff.")

%define PROFILE_ID            "emulator"
%define PROFILE_DESCRIPTION   "emulator: RAM already initialised, no DRAM commands"
%define PROFILE_REQUIRE_NV2A  1
%define PROFILE_CAPACITY_MIB  64      ; smallest configuration the emulator offers
%define PROFILE_RETENTION_MS  256     ; wait before re-reading test markers
%define PROFILE_ALLOW_RAM_PROBE 1     ; C code may look past 64 MiB (128 MiB option)

%assign PROFILE_OPEN_ITEMS 0

; Controller table: read-only checks only, so the interpreter is exercised
; without changing anything. Format and ops are described in preram.asm.
%macro PROFILE_CONTROLLER_TABLE 0
    MEMOP_POLL_NONZERO 0x10020C, 0xFFFFFFFF, 1000, \
        "PFB CSTATUS reads non-zero (emulator reports RAM size here)", \
        "hw/xbox/nv2a/pfb.c"
%endmacro
