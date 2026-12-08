; SPDX-License-Identifier: GPL-2.0-or-later
;
; Pre-RAM stage.
;
; Implements "Original Xbox cold-boot DDR bring-up — hardware behavior
; specification" (docs/specs/memory-bring-up.txt) sections 2, 3 and 5.
; Runs after entry.asm has loaded flat 32-bit segments and BEFORE anything
; touches RAM: no stack, no .data, no .bss.
;
; Rules for this file (spec section 2):
;   - code and tables live in ROM; CPU registers are the only scratch,
;   - no CALL/RET or PUSH/POP (they need a stack). Subroutines are entered
;     with LCALL, which puts the return address in EBP, and return with
;     `jmp ebp`. Subroutines never call other subroutines.
;   - values that must survive a subroutine are parked in MMX registers
;     (MM0-MM7), which need no memory. CR0.EM is clear from reset.
;   - interrupts stay disabled, caching stays off, other bus masters stay
;     idle (PCI bus-master enable is not set here),
;   - every wait is bounded; every failure ends in fail_common, which
;     reports a stage marker and halts without RAM.
;
; Register conventions:
;   EBP      link register for LCALL
;   EAX ECX EDX ESI EDI  scratch, clobbered by every subroutine
;   MM0      NV2A BAR0 (register block address)
;   MM1      NV2A BAR0 size
;   MM2-MM5  values kept for failure reports
;   MM6      controller-table pointer
;   MM7      loop counter for polls
;
; Exit: jumps to preram_done with EBX = qualified RAM size in MiB.
;
; The memory profile (src/mem/profiles/*.inc) is chosen at build time with
; `make MEMPROFILE=<name>`; the Makefile passes it as MEMPROFILE_FILE.

%include MEMPROFILE_FILE

extern preram_done
global preram_entry

; ---- constants -------------------------------------------------------------

COM1            equ 0x3F8
SUPERIO         equ 0x2E
DEBUGCON        equ 0xE9
POST_PORT       equ 0x80

PIT_CH2         equ 0x42
PIT_CMD         equ 0x43
PIT_CH2_MODE0   equ 0xB0            ; channel 2, lo/hi byte, mode 0, binary
PORT_61         equ 0x61            ; bit 0 gate 2, bit 1 speaker, bit 5 OUT2
PIT_TICKS_50US  equ 60              ; >= 50 us at 1.193182 MHz; longer if the
                                    ; real clock is slower, which is the safe
                                    ; direction for minimum delays

BRIDGE_DEV      equ 0x1E            ; AGP bridge 00:1e.0 (published PCI map)
NV2A_ID         equ 0x02A010DE      ; device 02a0, vendor 10de
NV2A_DEFAULT_BAR0 equ 0xFD000000    ; published Xbox map, used only if BAR0
                                    ; reads as unassigned at reset
NV_PMC_BOOT_0   equ 0x000000
NV_PFB          equ 0x100000        ; memory interface block
NV_PFB_CFG0     equ 0x100200
NV_PFB_CSTATUS  equ 0x10020C

CR0_CD          equ 0x40000000

SCRATCH         equ 0x00001000      ; word used by the data-line tests
TEST_START      equ 0x00001000      ; first boundary marker (4 KiB)

; Stage markers, sent to POST port 0x80 and printed.
ST_START        equ 0x10
ST_ROUTE        equ 0x11
ST_GPU          equ 0x12
ST_PFB          equ 0x13
ST_DELAY        equ 0x14
ST_CONTROLLER   equ 0x15
ST_DATALINES    equ 0x16
ST_MARKERS      equ 0x17
ST_RETENTION    equ 0x18
ST_DONE         equ 0x1F

; ---- macros ----------------------------------------------------------------

%define PCI_ADDR(b, d, f, r) (0x80000000 | ((b) << 16) | ((d) << 11) | ((f) << 8) | (r))

; PCI_RD32 bus, dev, fn, reg   -> EAX            (clobbers EDX)
%macro PCI_RD32 4
    mov eax, PCI_ADDR(%1, %2, %3, %4)
    mov dx, 0xCF8
    out dx, eax
    mov dx, 0xCFC
    in eax, dx
%endmacro

; PCI_WR32 bus, dev, fn, reg   value in ECX      (clobbers EAX, EDX)
%macro PCI_WR32 4
    mov eax, PCI_ADDR(%1, %2, %3, %4)
    mov dx, 0xCF8
    out dx, eax
    mov dx, 0xCFC
    mov eax, ecx
    out dx, eax
%endmacro

; Subroutine call through EBP.
%macro LCALL 1
    mov ebp, %%ret
    jmp %1
%%ret:
%endmacro

; Send AL to COM1 (bounded wait) and port 0xE9.  (clobbers EAX, ECX, EDX)
%macro PUTC_AL 0
    mov ah, al
    mov ecx, 100000
%%wait:
    mov dx, COM1 + 5
    in al, dx
    test al, 0x20           ; transmitter empty (reads 0xFF if absent)
    jnz %%send
    dec ecx
    jnz %%wait
%%send:
    mov al, ah
    mov dx, COM1
    out dx, al
    out DEBUGCON, al
%endmacro

; Print a string literal.                        (clobbers EAX-EDI)
%macro DBG 1
    mov esi, %%str
    LCALL dbg_str
    jmp %%after
%%str: db %1, 0
%%after:
%endmacro

; Print EAX as 0x + 8 hex digits.                     (clobbers EAX-EDI)
%macro DBG_HEX 0
    LCALL dbg_hex32
%endmacro

; Mark a stage: POST code + text.
%macro STAGE 2
    mov al, %1
    out POST_PORT, al
    DBG %2
%endmacro

; Fail with a stage code and message (never returns).
%macro FAIL 2
    mov esi, %%msg
    mov al, %1
    jmp fail_common
%%msg: db %2, 0
%endmacro

; Delay at least %1 microseconds (immediate or register other than ECX
; is fine; value is moved to ECX).               (clobbers EAX-EDI)
%macro DELAY_US 1
    mov ecx, %1
    LCALL delay_us
%endmacro

; ---- controller table format -----------------------------------------------
; Each entry is 7 dwords: op, register offset (from BAR0), mask, value,
; argument, description string, source string. Op 0 ends the table.

MEMOP_END           equ 0
MEMOP_K_WRITE       equ 1   ; reg = (reg & ~mask) | (value & mask), 32-bit
MEMOP_K_POLL        equ 2   ; wait until (reg & mask) == value, arg = timeout us
MEMOP_K_POLL_NZ     equ 3   ; wait until (reg & mask) != 0,   arg = timeout us
MEMOP_K_DELAY       equ 4   ; wait arg microseconds

%macro MEMOP_ENTRY 7
    dd %1, %2, %3, %4, %5
    dd %%desc, %%src
    [section .rodata]
%%desc: db %6, 0
%%src:  db %7, 0
    __SECT__
%endmacro

%macro MEMOP_WRITE 5    ; reg, mask, value, "what", "source"
    MEMOP_ENTRY MEMOP_K_WRITE, %1, %2, %3, 0, %4, %5
%endmacro
%macro MEMOP_POLL 6     ; reg, mask, expect, timeout_us, "what", "source"
    MEMOP_ENTRY MEMOP_K_POLL, %1, %2, %3, %4, %5, %6
%endmacro
%macro MEMOP_POLL_NONZERO 5 ; reg, mask, timeout_us, "what", "source"
    MEMOP_ENTRY MEMOP_K_POLL_NZ, %1, %2, 0, %3, %4, %5
%endmacro
%macro MEMOP_DELAY_US 3 ; us, "what", "source"
    MEMOP_ENTRY MEMOP_K_DELAY, 0, 0, 0, %1, %2, %3
%endmacro
; An operation the spec requires but no source defines yet.
%macro MEMOP_OPEN 1
    %assign PROFILE_OPEN_ITEMS PROFILE_OPEN_ITEMS + 1
    %warning OPEN controller item: %1
%endmacro

; The table goes in its own ROM section.
section .rodata.memops progbits alloc noexec nowrite align=4
memop_table:
    PROFILE_CONTROLLER_TABLE
    dd MEMOP_END, 0, 0, 0, 0, 0, 0

; Build gate (spec section 4): refuse a profile with open items.
%if PROFILE_OPEN_ITEMS > 0
    %error Memory profile PROFILE_ID has open controller items (see warnings above). Supply sourced definitions or bench evidence before building it; see docs/specs/memory-bring-up.txt section 4.
%endif

section .text.preram progbits alloc exec nowrite align=16
bits 32

; ============================================================================
preram_entry:
    ; Keep caching off (spec section 2). It is off from reset; make sure.
    mov eax, cr0
    or eax, CR0_CD
    mov cr0, eax

    ; Diagnostic channel. COM1 on the Super I/O exists on debug kits and in
    ; the emulator setup; retail boards lack it, so the same text also goes
    ; to port 0xE9 and every stage writes a POST code to port 0x80. Which
    ; of these is observable on a given board must be checked on the
    ; specimen (spec section 2).
    mov dx, SUPERIO
    mov al, 0x55            ; enter configuration
    out dx, al
    mov al, 0x07            ; logical device select
    out dx, al
    inc dx
    mov al, 0x04            ; serial port 1
    out dx, al
    dec dx
    mov al, 0x60
    out dx, al
    inc dx
    mov al, COM1 >> 8
    out dx, al
    dec dx
    mov al, 0x61
    out dx, al
    inc dx
    mov al, COM1 & 0xFF
    out dx, al
    dec dx
    mov al, 0x70
    out dx, al
    inc dx
    mov al, 4
    out dx, al
    dec dx
    mov al, 0x30
    out dx, al
    inc dx
    mov al, 1               ; activate
    out dx, al
    dec dx
    mov al, 0xAA            ; exit configuration
    out dx, al

    mov dx, COM1 + 1
    xor al, al
    out dx, al              ; no UART interrupts
    mov dx, COM1 + 3
    mov al, 0x80
    out dx, al              ; DLAB
    mov dx, COM1
    mov al, 1
    out dx, al              ; 115200 baud
    mov dx, COM1 + 1
    xor al, al
    out dx, al
    mov dx, COM1 + 3
    mov al, 0x03
    out dx, al              ; 8N1
    mov dx, COM1 + 2
    mov al, 0xC7
    out dx, al              ; FIFO
    mov dx, COM1 + 4
    mov al, 0x03
    out dx, al

    STAGE ST_START, `\npre-RAM: start, profile `
    DBG PROFILE_DESCRIPTION
    DBG `\n`

; ---- delay source (spec section 3) ------------------------------------------
    STAGE ST_DELAY, `pre-RAM: delay source = 8254 channel 2, polled\n`
    DELAY_US 1000           ; fails (bounded) if the counter never expires

; ---- route to the GPU register block (spec section 2) -----------------------
%if PROFILE_REQUIRE_NV2A
    STAGE ST_ROUTE, `pre-RAM: PCI route to NV2A\n`

    PCI_RD32 0, BRIDGE_DEV, 0, 0x0C
    shr eax, 16
    and al, 0x7F
    cmp al, 1
    je .bridge_ok
    FAIL ST_ROUTE, "no PCI-to-PCI bridge at 00:1e.0"
.bridge_ok:
    ; Bus numbers: primary 0, secondary 1, subordinate 1.
    PCI_RD32 0, BRIDGE_DEV, 0, 0x18
    and eax, 0xFF000000
    or eax, 0x00010100
    mov ecx, eax
    PCI_WR32 0, BRIDGE_DEV, 0, 0x18

    PCI_RD32 1, 0, 0, 0x00
    movd mm2, eax
    cmp eax, NV2A_ID
    je .id_ok
    DBG "  read ID "
    movd eax, mm2
    DBG_HEX
    DBG `\n`
    FAIL ST_ROUTE, "01:00.0 is not 10de:02a0"
.id_ok:
    DBG "  01:00.0 = 10de:02a0, BAR0 at reset = "
    PCI_RD32 1, 0, 0, 0x10
    movd mm2, eax
    DBG_HEX
    DBG `\n`

    ; Size BAR0 (memory decode is off from reset), then restore it.
    mov ecx, 0xFFFFFFFF
    PCI_WR32 1, 0, 0, 0x10
    PCI_RD32 1, 0, 0, 0x10
    and eax, 0xFFFFFFF0
    neg eax                 ; size = ~mask + 1
    movd mm1, eax
    movd ecx, mm2
    PCI_WR32 1, 0, 0, 0x10

    ; Use what decodes at reset; assign the published address only if
    ; BAR0 is unassigned.
    movd eax, mm2
    and eax, 0xFFFFFFF0
    jnz .bar_set
    mov ecx, NV2A_DEFAULT_BAR0
    PCI_WR32 1, 0, 0, 0x10
    mov eax, NV2A_DEFAULT_BAR0
.bar_set:
    movd mm0, eax
    DBG "  using BAR0 = "
    movd eax, mm0
    DBG_HEX
    DBG ", size "
    movd eax, mm1
    DBG_HEX
    DBG `\n`

    ; Bridge memory window = exactly BAR0's range.
    movd eax, mm0
    mov ecx, eax
    shr ecx, 16
    movd edx, mm1
    add eax, edx
    dec eax
    and eax, 0xFFF00000
    or ecx, eax
    PCI_WR32 0, BRIDGE_DEV, 0, 0x20

    ; Memory decode only. No bus mastering, no I/O.
    PCI_RD32 0, BRIDGE_DEV, 0, 0x04
    and eax, 0xFFFF0000
    or eax, 0x0002
    mov ecx, eax
    PCI_WR32 0, BRIDGE_DEV, 0, 0x04
    PCI_RD32 1, 0, 0, 0x04
    and eax, 0xFFFF0000
    or eax, 0x0002
    mov ecx, eax
    PCI_WR32 1, 0, 0, 0x04

; ---- chip ID (spec section 2) -----------------------------------------------
    STAGE ST_GPU, "pre-RAM: NV2A chip ID = "
    movd esi, mm0
    mov eax, [esi + NV_PMC_BOOT_0]
    movd mm2, eax
    DBG_HEX
    DBG `\n`
    movd eax, mm2
    shr eax, 20
    cmp al, 0x2A            ; chipset field: NV2A
    je .chip_ok
    FAIL ST_GPU, "chip ID is not plausible for an NV2A"
.chip_ok:

; ---- read-only memory controller snapshot (spec section 4) ------------------
    STAGE ST_PFB, "pre-RAM: PFB CFG0 = "
    movd esi, mm0
    mov eax, [esi + NV_PFB_CFG0]
    DBG_HEX
    DBG ", CSTATUS = "
    movd esi, mm0
    mov eax, [esi + NV_PFB_CSTATUS]
    DBG_HEX
    DBG `\n`
%endif

; ---- controller operations from the profile (spec sections 3-4) ------------
    STAGE ST_CONTROLLER, `pre-RAM: controller table\n`
    mov eax, memop_table
    movd mm6, eax
.op_next:
    movd edi, mm6
    mov eax, [edi]
    test eax, eax
    jz .op_done

    DBG "  - "
    movd edi, mm6
    mov esi, [edi + 20]
    LCALL dbg_str
    DBG " ["
    movd edi, mm6
    mov esi, [edi + 24]
    LCALL dbg_str
    DBG `]\n`

    movd edi, mm6
    mov eax, [edi]
    cmp eax, MEMOP_K_WRITE
    je .op_write
    cmp eax, MEMOP_K_DELAY
    je .op_delay
    cmp eax, MEMOP_K_POLL
    je .op_poll
    cmp eax, MEMOP_K_POLL_NZ
    je .op_poll
    FAIL ST_CONTROLLER, "unknown controller table op"

.op_write:
    movd esi, mm0
    add esi, [edi + 4]
    mov eax, [esi]
    mov ecx, [edi + 8]
    not ecx
    and eax, ecx
    mov ecx, [edi + 12]
    and ecx, [edi + 8]
    or eax, ecx
    mov [esi], eax
    jmp .op_advance

.op_delay:
    mov ecx, [edi + 16]
    LCALL delay_us
    jmp .op_advance

.op_poll:
    ; MM7 = remaining 50 us slices.
    mov eax, [edi + 16]
    add eax, 49
    xor edx, edx
    mov ecx, 50
    div ecx
    inc eax
    movd mm7, eax
.poll_again:
    movd edi, mm6
    movd esi, mm0
    add esi, [edi + 4]
    mov eax, [esi]
    and eax, [edi + 8]
    cmp dword [edi], MEMOP_K_POLL_NZ
    jne .poll_eq
    test eax, eax
    jnz .op_advance
    jmp .poll_wait
.poll_eq:
    cmp eax, [edi + 12]
    je .op_advance
.poll_wait:
    movd eax, mm7
    dec eax
    jz .poll_timeout
    movd mm7, eax
    DELAY_US 50
    jmp .poll_again
.poll_timeout:
    FAIL ST_CONTROLLER, "controller poll timed out"

.op_advance:
    movd eax, mm6
    add eax, 28
    movd mm6, eax
    jmp .op_next
.op_done:

; ---- register-only RAM tests (spec section 5) -------------------------------
    ; Walking one and walking zero on one scratch word: every data line
    ; must be able to hold 1 and 0 on its own.
    STAGE ST_DATALINES, `pre-RAM: data lines (walking 1 and 0)\n`
    mov edi, SCRATCH
    mov eax, 1
.walk:
    mov [edi], eax
    mov ecx, [edi]
    cmp ecx, eax
    jne .walk_fail
    not eax
    mov [edi], eax
    mov ecx, [edi]
    cmp ecx, eax
    jne .walk_fail
    not eax
    shl eax, 1
    jnz .walk
    jmp .walk_ok
.walk_fail:
    movd mm3, edi
    movd mm4, eax
    movd mm5, ecx
    jmp report_mismatch
.walk_ok:

    ; Address lines: a distinct marker at 0 and at every power-of-two
    ; address from 4 KiB up to the profile capacity, so each address bit
    ; (and so each candidate row, bank and chip-select bit) is exercised
    ; alone. All markers are written before any is read, which exposes
    ; aliasing. Stays inside the profile's known physical range.
    STAGE ST_MARKERS, "pre-RAM: address lines, markers up to "
    mov eax, PROFILE_CAPACITY_MIB
    shl eax, 20
    DBG_HEX
    DBG `\n`

%define MARKER(a) ((a) ^ 0xA5C3E1F0)
    xor edi, edi
    mov dword [edi], MARKER(0)
    mov edi, TEST_START
.mark_write:
    mov eax, edi
    xor eax, 0xA5C3E1F0
    mov [edi], eax
    shl edi, 1
    cmp edi, PROFILE_CAPACITY_MIB << 20
    jb .mark_write

    LCALL check_markers

    ; Retention: leave the markers for many refresh intervals and check
    ; them again (spec section 5).
    STAGE ST_RETENTION, "pre-RAM: retention, waiting ms: "
    mov eax, PROFILE_RETENTION_MS
    DBG_HEX
    DBG `\n`
    DELAY_US PROFILE_RETENTION_MS * 1000
    LCALL check_markers

    ; Reinitialise the scratch locations before RAM is used for real.
    xor eax, eax
    mov [SCRATCH], eax
    mov [0], eax
    mov edi, TEST_START
.mark_clear:
    mov [edi], eax
    shl edi, 1
    cmp edi, PROFILE_CAPACITY_MIB << 20
    jb .mark_clear

    STAGE ST_DONE, "pre-RAM: RAM qualified, MiB = "
    mov eax, PROFILE_CAPACITY_MIB
    DBG_HEX
    DBG `\n`

    emms                    ; leave the x87/MMX state clean for C
    mov ebx, PROFILE_CAPACITY_MIB
    jmp preram_done

; ============================================================================
; Subroutines (entered with LCALL, return with jmp ebp, never nested).

; check_markers: verify the address-line markers. Falls into
; report_mismatch on the first wrong value.
check_markers:
    xor edi, edi
    mov eax, MARKER(0)
    mov ecx, [edi]
    cmp ecx, eax
    jne .bad
    mov edi, TEST_START
.loop:
    mov eax, edi
    xor eax, 0xA5C3E1F0
    mov ecx, [edi]
    cmp ecx, eax
    jne .bad
    shl edi, 1
    cmp edi, PROFILE_CAPACITY_MIB << 20
    jb .loop
    jmp ebp
.bad:
    movd mm3, edi
    movd mm4, eax
    movd mm5, ecx
    jmp report_mismatch

; dbg_str: print the zero-terminated ROM string at ESI.
dbg_str:
.next:
    mov al, [esi]
    test al, al
    jz .done
    inc esi
    cmp al, 10
    jne .put
    mov al, 13
    PUTC_AL
    mov al, 10
.put:
    PUTC_AL
    jmp .next
.done:
    jmp ebp

; dbg_hex32: print EAX as 0x followed by eight hex digits.
dbg_hex32:
    mov edi, eax
    mov al, '0'
    PUTC_AL
    mov al, 'x'
    PUTC_AL
    mov esi, 8
.digit:
    rol edi, 4
    mov eax, edi
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .put
    add al, 7
.put:
    PUTC_AL
    dec esi
    jnz .digit
    jmp ebp

; delay_us: wait at least ECX microseconds using 8254 channel 2, in 50 us
; slices. Each slice is bounded; a counter that never expires is a failure.
delay_us:
    add ecx, 49
    mov eax, ecx
    xor edx, edx
    mov ecx, 50
    div ecx
    mov esi, eax
    test esi, esi
    jz .done
    in al, PORT_61
    and al, 0xFC
    or al, 0x01             ; gate on, speaker off
    out PORT_61, al
.slice:
    mov al, PIT_CH2_MODE0
    out PIT_CMD, al
    mov al, PIT_TICKS_50US
    out PIT_CH2, al
    xor al, al
    out PIT_CH2, al
    mov ecx, 2000000
.poll:
    in al, PORT_61
    test al, 0x20
    jnz .expired
    dec ecx
    jnz .poll
    mov esi, .msg
    mov al, ST_DELAY
    jmp fail_common
.expired:
    dec esi
    jnz .slice
    in al, PORT_61
    and al, 0xFC
    out PORT_61, al
.done:
    jmp ebp
.msg: db "8254 channel 2 never expired", 0

; ============================================================================
; Failure paths (no return).

; MM3 = address, MM4 = expected, MM5 = read.
report_mismatch:
    DBG `\n*** pre-RAM memory mismatch at `
    movd eax, mm3
    DBG_HEX
    DBG ": wrote "
    movd eax, mm4
    DBG_HEX
    DBG ", read "
    movd eax, mm5
    DBG_HEX
    DBG `\n`
    mov esi, .msg
    mov al, ST_MARKERS
    jmp fail_common
.msg: db "RAM test failed", 0

; AL = stage code, ESI = message.
fail_common:
    out POST_PORT, al
    mov edi, esi            ; keep the message across the prints below
    movd mm2, edi
    and eax, 0xFF
    movd mm3, eax
    DBG `\n*** pre-RAM failure, stage `
    movd eax, mm3
    DBG_HEX
    DBG ": "
    movd esi, mm2
    LCALL dbg_str
    DBG `\nHalted.\n`
    DBG "[fw-status] failed: pre-RAM stage "
    movd eax, mm3
    DBG_HEX
    DBG ": "
    movd esi, mm2
    LCALL dbg_str
    DBG `\n`
.halt:
    cli
    hlt
    jmp .halt

section .note.GNU-stack noalloc noexec nowrite progbits
