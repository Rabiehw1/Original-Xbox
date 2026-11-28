; SPDX-License-Identifier: GPL-2.0-or-later
;
; Interrupt and exception entry stubs.
;
; Written from the Intel SDM Vol. 3, "Interrupt and Exception Handling":
; which exceptions push an error code, the stack frame on entry, and IRET.
; Every stub leaves the same frame layout (struct isr_frame in idt.h) and
; calls isr_dispatch(frame), which returns the frame to restore.

extern isr_dispatch

section .text
bits 32

; Exceptions without an error code: push a dummy 0 so frames match.
%macro ISR_NOERR 1
global isr_stub_%1
isr_stub_%1:
    push dword 0
    push dword %1
    jmp isr_common
%endmacro

; Exceptions where the CPU pushes an error code.
%macro ISR_ERR 1
global isr_stub_%1
isr_stub_%1:
    push dword %1
    jmp isr_common
%endmacro

; Error code pushed for vectors 8, 10-14, 17 (SDM table 6-1).
%assign v 0
%rep 32
  %if v == 8 || (v >= 10 && v <= 14) || v == 17
    ISR_ERR v
  %else
    ISR_NOERR v
  %endif
  %assign v v+1
%endrep

; Hardware IRQs 0-15 are remapped to vectors 0x20-0x2F.
%assign v 0x20
%rep 16
    ISR_NOERR v
  %assign v v+1
%endrep

; Software rescheduling gate (SCHED_VECTOR in sched.h).
ISR_NOERR 48

isr_common:
    pushad
    push ds
    push es
    push fs
    push gs
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    cld
    mov eax, esp
    and esp, -16
    sub esp, 12
    push eax                ; struct isr_frame *
    call isr_dispatch
    mov esp, eax
    pop gs
    pop fs
    pop es
    pop ds
    popad
    add esp, 8              ; vector + error code
    iretd

; Table of stub addresses for idt.c.
section .rodata
global isr_stub_table
isr_stub_table:
%assign v 0
%rep 32
    dd isr_stub_%+v
  %assign v v+1
%endrep
%assign v 0x20
%rep 16
    dd isr_stub_%+v
  %assign v v+1
%endrep
    dd isr_stub_48

section .note.GNU-stack noalloc noexec nowrite progbits
