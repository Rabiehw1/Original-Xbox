; SPDX-License-Identifier: GPL-2.0-or-later
;
; Helpers for calling into, and resuming, title code. Original code.

BITS 32
section .text

; uint32_t xbox_call_title(uint16_t fs, uint32_t fn, uint32_t nargs,
;                          const uint32_t *args)
; Pushes args (last first), calls fn with FS loaded, then restores ESP from
; EBP, so stdcall and cdecl callees both work.
global xbox_call_title
xbox_call_title:
    push ebp
    mov ebp, esp
    push ebx
    push esi
    push fs
    mov ebx, [ebp + 8]          ; fs
    mov eax, [ebp + 12]         ; fn
    mov ecx, [ebp + 16]         ; nargs
    mov esi, [ebp + 20]         ; args
.push:
    test ecx, ecx
    jz .call
    dec ecx
    push dword [esi + ecx * 4]
    jmp .push
.call:
    mov fs, bx
    call eax
    lea esp, [ebp - 12]
    pop fs
    pop esi
    pop ebx
    pop ebp
    ret

; _Noreturn void xbox_resume_context(const struct xbox_context *ctx)
; Restores the integer registers, ESP, EFLAGS and EIP from an Xbox CONTEXT
; (offsets computed from nxdk's xboxdef.h: Edi 0x208 .. Ebp 0x220, Eip
; 0x224, EFlags 0x22c, Esp 0x230; sizeof(CONTEXT) = 0x238) and jumps to EIP. Same privilege level, so the new
; stack gets EFLAGS/CS/EIP pushed for an IRETD.
CTX_EDI   equ 0x208
CTX_ESI   equ 0x20c
CTX_EBX   equ 0x210
CTX_EDX   equ 0x214
CTX_ECX   equ 0x218
CTX_EAX   equ 0x21c
CTX_EBP   equ 0x220
CTX_EIP   equ 0x224
CTX_CS    equ 0x228
CTX_EFL   equ 0x22c
CTX_ESP   equ 0x230

global xbox_resume_context
xbox_resume_context:
    mov esi, [esp + 4]
    mov edi, [esi + CTX_ESP]
    sub edi, 12                 ; room for an IRETD frame below new ESP
    mov eax, [esi + CTX_EIP]
    mov [edi], eax
    mov dword [edi + 4], 0x08   ; flat code selector
    mov eax, [esi + CTX_EFL]
    mov [edi + 8], eax
    mov esp, edi
    mov edi, [esi + CTX_EDI]
    mov ebx, [esi + CTX_EBX]
    mov edx, [esi + CTX_EDX]
    mov ecx, [esi + CTX_ECX]
    mov eax, [esi + CTX_EAX]
    mov ebp, [esi + CTX_EBP]
    mov esi, [esi + CTX_ESI]
    iretd

; void xbox_seh_fault_entry(void) -- reached by IRETD from the fault
; handler with EAX = per-task scratch holding {EXCEPTION_RECORD, CONTEXT}
; and the title's ESP unchanged. Copies the scratch onto the title stack
; (below a 256-byte gap) and calls xbox_seh_dispatch_fault(record, ctx),
; which never returns.
extern xbox_seh_dispatch_fault
SCRATCH_BYTES equ 0x290          ; sizeof record (0x50) + context (0x238), rounded
global xbox_seh_fault_entry
xbox_seh_fault_entry:
    sub esp, 256 + SCRATCH_BYTES
    and esp, -16
    mov esi, eax
    mov edi, esp
    mov ecx, SCRATCH_BYTES / 4
    cld
    rep movsd
    mov eax, esp
    lea edx, [eax + 0x50]       ; CONTEXT follows the record
    push edx
    push eax
    call xbox_seh_dispatch_fault
.hang:
    cli
    hlt
    jmp .hang

; void STDCALL RtlRaiseException(EXCEPTION_RECORD *record)
; Captures the caller's state in a CONTEXT on the stack (resuming it
; continues right after the call) and hands both to xbox_seh_raise.
extern xbox_seh_raise
global xbox_rtl_raise_exception
xbox_rtl_raise_exception:
    pushfd                          ; [esp] eflags, [+4] return, [+8] record
    sub esp, 0x238
    mov [esp + CTX_EAX], eax
    mov [esp + CTX_EBX], ebx
    mov [esp + CTX_ECX], ecx
    mov [esp + CTX_EDX], edx
    mov [esp + CTX_ESI], esi
    mov [esp + CTX_EDI], edi
    mov [esp + CTX_EBP], ebp
    mov eax, [esp + 0x238]
    mov [esp + CTX_EFL], eax
    mov eax, [esp + 0x238 + 4]
    mov [esp + CTX_EIP], eax
    lea eax, [esp + 0x238 + 12]     ; caller ESP once this stdcall returns
    mov [esp + CTX_ESP], eax
    mov dword [esp + CTX_CS], 0x08
    mov dword [esp], 0x00010003     ; CONTEXT_CONTROL | CONTEXT_INTEGER
    lea edi, [esp + 4]              ; clear FloatSave
    mov ecx, 0x204 / 4
    xor eax, eax
    cld
    rep stosd
    mov edx, esp
    push edx                        ; ctx
    push dword [edx + 0x238 + 8]    ; record
    call xbox_seh_raise             ; does not return

; void STDCALL RtlUnwind(void *target_frame, void *target_ip,
;                        EXCEPTION_RECORD *record, void *return_value)
; xbox_seh_unwind runs and unlinks the handlers. Then return to the
; caller, or, if target_ip is set, continue there with the caller's
; registers, ESP as after this call, and EAX = return_value.
extern xbox_seh_unwind
global xbox_rtl_unwind
xbox_rtl_unwind:
    push ebp
    mov ebp, esp                    ; [+4] ret [+8] frame [+12] ip
    push ebx                        ; [+16] record [+20] return value
    push esi
    push edi
    push dword [ebp + 4]
    push dword [ebp + 16]
    push dword [ebp + 8]
    call xbox_seh_unwind
    add esp, 12
    pop edi
    pop esi
    pop ebx
    mov ecx, [ebp + 12]
    test ecx, ecx
    jnz .to_target
    pop ebp
    ret 16
.to_target:
    mov eax, [ebp + 20]
    mov edx, [ebp]                  ; caller's EBP
    lea esp, [ebp + 24]
    mov ebp, edx
    jmp ecx

section .note.GNU-stack noalloc noexec nowrite progbits
