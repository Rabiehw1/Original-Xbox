; SPDX-License-Identifier: GPL-2.0-or-later
;
; Kernel call tracing for titles (see xbox-calltrace.c). Each traced import
; points at a 10-byte stub, "push ordinal; jmp xbox_trace_entry". The entry
; records the call, swaps the caller's return address for
; xbox_trace_exit and jumps to the real export with the caller's stack and
; registers unchanged, so stdcall, cdecl and fastcall all work. Original
; code.

bits 32
section .text

global xbox_trace_entry
global xbox_trace_exit
global xbox_trace_lock_entry
extern xbox_trace_try_lock
extern xbox_trace_enter
extern xbox_trace_leave

global xbox_trace_stubs
align 16
xbox_trace_stubs:
%assign ordinal 0
%rep 400                       ; documented retail and debug kernel ordinals
    push strict dword ordinal
%if ordinal == 277 || ordinal == 294
    jmp near xbox_trace_lock_entry
%else
    jmp near xbox_trace_entry
%endif
%assign ordinal ordinal + 1
%endrep

; RtlEnter/LeaveCriticalSection are void stdcall functions with one
; argument. Keep the original stub stack intact if a full trace is needed.
xbox_trace_lock_entry:
    push eax
    push ecx
    push edx
    push dword [esp + 20]       ; critical section
    push dword [esp + 16]       ; ordinal
    call xbox_trace_try_lock
    add esp, 8
    test eax, eax
    pop edx
    pop ecx
    pop eax
    jz xbox_trace_entry
    add esp, 4                 ; discard ordinal
    ret 4

xbox_trace_entry:
    ; [esp] = ordinal, [esp+4] = caller's return address
    push eax
    push ecx
    push edx
    ; [esp+12] = ordinal, [esp+16] = return address
    lea eax, [esp + 16]         ; address of the return slot
    push eax
    push dword [esp + 20]       ; return address
    push dword [esp + 20]       ; ordinal
    call xbox_trace_enter       ; cdecl (ordinal, return, slot) -> target
    add esp, 12
    mov [esp + 12], eax         ; the ordinal slot becomes the jump target
    mov dword [esp + 16], xbox_trace_exit
    pop edx
    pop ecx
    pop eax
    ret                         ; to the export; it returns to xbox_trace_exit

xbox_trace_exit:
    ; The export returned (and popped its own arguments, if stdcall), so
    ; esp is just above them. eax, ecx and edx go back exactly as the export
    ; left them.
    ;
    ; After a real call the slot that held the return address still holds
    ; it, and some titles read that slot later as an uninitialised local
    ; (Star Wars: Obi-Wan chooses its startup path from one). So nothing
    ; here may write at or just below esp: the work happens 128 bytes
    ; further down, xbox_trace_leave puts the caller's address back in the
    ; original slot, and "ret 124" returns and restores esp in one
    ; instruction.
    sub esp, 128
    push eax
    push ecx
    push edx
    lea edx, [esp + 140]        ; stack pointer as the export left it
    push edx
    push eax
    call xbox_trace_leave       ; cdecl (result, esp) -> return address
    add esp, 8
    mov [esp + 12], eax         ; just above the saved registers
    pop edx
    pop ecx
    pop eax
    ret 124                     ; to the caller, with esp back where it was

section .rodata
align 4
global xbox_trace_stub_count
xbox_trace_stub_count: dd ordinal

section .bss
align 4
global xbox_trace_targets
xbox_trace_targets: resd ordinal
