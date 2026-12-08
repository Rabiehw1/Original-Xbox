; SPDX-License-Identifier: GPL-2.0-or-later
;
; Memory profile: stock qemu-system-i386 (generic PC, no Xbox GPU).
;
; Only for `make run-qemu`, which checks the pre-RAM diagnostics, delay
; source, register-only RAM tests and handoff on a second emulator.

%define PROFILE_ID            "qemu-pc"
%define PROFILE_DESCRIPTION   "generic PC: no NV2A, RAM already initialised"
%define PROFILE_REQUIRE_NV2A  0
%define PROFILE_CAPACITY_MIB  64
%define PROFILE_RETENTION_MS  256
%define PROFILE_ALLOW_RAM_PROBE 1

%assign PROFILE_OPEN_ITEMS 0

%macro PROFILE_CONTROLLER_TABLE 0
%endmacro
