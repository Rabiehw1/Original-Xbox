; SPDX-License-Identifier: GPL-2.0-or-later
;
; Memory profile: retail board with four Samsung K4D263238M-QC50 chips
; (4 x 128 Mbit = 64 MiB shared by CPU and GPU).
;
; Follows "Original Xbox cold-boot DDR bring-up — hardware behavior
; specification" (docs/specs/memory-bring-up.txt), sections 1, 3 and 4.
;
; STATUS: INCOMPLETE. The spec's sources establish the DRAM command
; sequence and identify the controller block (PFB), but not the NV2A
; register operations that issue those commands. Every such operation
; below is an OPEN item. The build refuses this profile while any item is
; open (see PROFILE_OPEN_ITEMS), so nothing unconfirmed can run on a
; console.
;
; To close an item, replace its MEMOP_OPEN line with MEMOP_WRITE /
; MEMOP_POLL / MEMOP_DELAY_US entries, each citing its source: a sourced
; register definition or a repeatable bench observation recorded under
; docs/bench/ (register offset, access width, writable mask, value or field
; encoding, ordering, readback, and the supporting trace). Spec section 4.

%define PROFILE_ID            "samsung-k4d263238m"
%define PROFILE_DESCRIPTION   "retail board, 4x Samsung K4D263238M-QC50 (64 MiB)"
%define PROFILE_REQUIRE_NV2A  1
%define PROFILE_CAPACITY_MIB  64      ; spec section 1
%define PROFILE_ALLOW_RAM_PROBE 0     ; spec section 5: qualified capacity only

; Board record (spec section 1). Fill in from the specimen.
%define BOARD_REVISION        "OPEN"
%define NV2A_STEPPING         "OPEN"
%define DRAM_MARKINGS         "K4D263238M-QC50 (confirm on specimen)"

; ---- DRAM timing (Samsung K4D263238M-QC50 datasheet Rev. 1.3) ------------
; Not filled in: the datasheet could not be retrieved when this profile was
; written, and these must come from the datasheet itself, not memory.
; Values are nanoseconds unless noted. 0 = OPEN.
%define DRAM_T_POWERUP_US     200     ; spec section 3 (at least 200 us)
%define DRAM_DLL_RESET_CLKS   200     ; spec section 3 (at least 200 clocks)
%define DRAM_T_RP_NS          0       ; OPEN: precharge period
%define DRAM_T_RFC_NS         0       ; OPEN: auto refresh period
%define DRAM_T_MRD_NS         0       ; OPEN: mode register set cycle
%define DRAM_CAS_LATENCY      0       ; OPEN: validated CAS latency
%define DRAM_BURST_LENGTH     0       ; OPEN: validated burst length
%define DRAM_BURST_TYPE       0       ; OPEN: 0 = sequential, 1 = interleaved
%define DRAM_REFRESH_INTERVAL_NS 0    ; OPEN: from refresh count per period
%define MEM_CLOCK_MHZ         0       ; OPEN: memory clock on this board

; Retention test: a multiple of the refresh period. OPEN until the
; refresh interval is known; 256 ms is a placeholder.
%define PROFILE_RETENTION_MS  256

; Round a nanosecond minimum up to whole memory clocks (spec section 3).
; Use only once MEM_CLOCK_MHZ is known.
%define NS_TO_CLKS(ns) (((ns) * MEM_CLOCK_MHZ + 999) / 1000)

; ---- open items -----------------------------------------------------------
%assign PROFILE_OPEN_ITEMS 0

; Datasheet values still missing count as open items too.
%macro TIMING_REQUIRED 2
    %if %1 == 0
        %assign PROFILE_OPEN_ITEMS PROFILE_OPEN_ITEMS + 1
        %warning OPEN datasheet value: %2
    %endif
%endmacro
TIMING_REQUIRED DRAM_T_RP_NS, "tRP"
TIMING_REQUIRED DRAM_T_RFC_NS, "tRFC"
TIMING_REQUIRED DRAM_T_MRD_NS, "tMRD"
TIMING_REQUIRED DRAM_CAS_LATENCY, "CAS latency"
TIMING_REQUIRED DRAM_BURST_LENGTH, "burst length"
TIMING_REQUIRED DRAM_REFRESH_INTERVAL_NS, "refresh interval"
TIMING_REQUIRED MEM_CLOCK_MHZ, "memory clock"

%macro PROFILE_CONTROLLER_TABLE 0
    ; Spec section 2: memory clock source and controller geometry/timing
    ; must be configured before any DRAM command; none is sourced yet.
    MEMOP_OPEN "memory clock (PLL) setup for the DDR interface"
    MEMOP_OPEN "controller geometry: rows/banks/columns/chip selects, auto-precharge address bit"
    MEMOP_OPEN "controller timing fields (tRP, tRFC, tMRD, CAS latency, ...) and their encodings"
    MEMOP_OPEN "hold CKE low while power and CK stabilise; present NOP and raise CKE"
    MEMOP_DELAY_US DRAM_T_POWERUP_US, \
        "at least 200 us of stable power and clock", "spec section 3"
    MEMOP_OPEN "a. PRECHARGE ALL, then observe tRP"
    MEMOP_OPEN "b. load extended mode register: DLL enabled"
    MEMOP_OPEN "c. load mode register: DLL reset asserted"
    MEMOP_OPEN "d. PRECHARGE ALL, then observe tRP"
    MEMOP_OPEN "e. two AUTO REFRESH commands, tRFC after each"
    MEMOP_OPEN "f. load operational mode register: DLL reset deasserted, CL/BL/BT"
    MEMOP_OPEN "wait 200 memory clocks after DLL reset before normal traffic"
    MEMOP_OPEN "enable periodic refresh and verify the delivered interval"
%endmacro
