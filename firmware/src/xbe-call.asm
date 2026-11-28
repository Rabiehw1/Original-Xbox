; SPDX-License-Identifier: GPL-2.0-or-later
BITS 32
section .text
global xbe_call_on_stack
global xbe_return_to_kernel

; cdecl: entry, stack_top, fs, address of saved stack, argument.
; The saved kernel frame also lets PsTerminateSystemThread leave a title
; stack without returning through frames owned by the title.
xbe_call_on_stack:
    push ebp
    push edi
    push esi
    push ebx
    push fs
    mov ebx, esp
    mov eax, [ebx + 24]
    mov edx, [ebx + 36]
    mov [edx], ebx
    mov dx, [ebx + 32]
    mov fs, dx
    mov esp, [ebx + 28]
    sub esp, 12
    push dword [ebx + 40]
    call eax
    mov esp, ebx
.restore:
    pop fs
    pop ebx
    pop esi
    pop edi
    pop ebp
    ret

; cdecl: saved kernel stack, title exit status.
xbe_return_to_kernel:
    mov eax, [esp + 8]
    mov esp, [esp + 4]
    jmp xbe_call_on_stack.restore

section .note.GNU-stack noalloc noexec nowrite progbits
