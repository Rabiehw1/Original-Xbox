; SPDX-License-Identifier: GPL-2.0-or-later
;
; Kernel call tracing for titles (see xbox-calltrace.c). Each traced import
; points at a 10-byte stub, "push index; jmp xbox_trace_entry". The entry
; records the call, swaps the caller's return address for
; xbox_trace_exit and jumps to the real export with the caller's stack and
; registers unchanged, so stdcall, cdecl and fastcall all work. Original
; code.

bits 32
section .text

global xbox_trace_entry
global xbox_trace_exit
extern xbox_trace_enter
extern xbox_trace_leave

xbox_trace_entry:
    ; [esp] = stub index, [esp+4] = caller's return address
    push eax
    push ecx
    push edx
    ; [esp+12] = index, [esp+16] = return address
    lea eax, [esp + 16]         ; address of the return slot
    push eax
    push dword [esp + 20]       ; return address
    push dword [esp + 20]       ; index
    call xbox_trace_enter       ; cdecl (index, return, slot) -> target
    add esp, 12
    mov [esp + 12], eax         ; the index slot becomes the jump target
    mov dword [esp + 16], xbox_trace_exit
    pop edx
    pop ecx
    pop eax
    ret                         ; to the export; it returns to xbox_trace_exit

xbox_trace_exit:
    ; The export returned (and popped its own arguments, if stdcall).
    ; eax, ecx and edx are passed back exactly as the export left them.
    push eax                    ; becomes the caller's return address
    push eax
    push ecx
    push edx
    lea edx, [esp + 16]         ; stack pointer as the export left it
    push edx
    push eax
    call xbox_trace_leave       ; cdecl (result, esp) -> return address
    add esp, 8
    mov [esp + 12], eax
    pop edx
    pop ecx
    pop eax
    ret
