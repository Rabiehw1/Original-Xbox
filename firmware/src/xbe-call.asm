; SPDX-License-Identifier: GPL-2.0-or-later
BITS 32
section .text
global xbe_call_on_stack

; cdecl: uint32_t xbe_call_on_stack(uint32_t entry, void *stack_top, uint32_t fs)
; The scheduler saves the active ESP on a context switch, so the title can
; sleep on its own stack. Keep the caller's stack pointer in a cdecl-saved
; register and restore it before the kernel frees the title stack.
xbe_call_on_stack:
    push ebx
    mov ebx, esp
    mov eax, [ebx + 8]
    push fs
    mov dx, [ebx + 16]
    mov fs, dx
    mov esp, [ebx + 12]
    call eax
    lea esp, [ebx - 4]
    pop fs
    mov esp, ebx
    pop ebx
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
