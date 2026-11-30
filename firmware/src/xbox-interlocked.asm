; SPDX-License-Identifier: GPL-2.0-or-later
;
; Interlocked kernel exports (ordinals 51-55), fastcall: the first argument
; in ecx, the second in edx, any third on the stack. Signatures from nxdk
; xboxkrnl.h. Original code.

bits 32
section .text

global xbox_interlocked_compare_exchange
global xbox_interlocked_decrement
global xbox_interlocked_increment
global xbox_interlocked_exchange
global xbox_interlocked_exchange_add

; LONG InterlockedCompareExchange(PLONG Destination, LONG Exchange,
;                                 LONG Comparand)
xbox_interlocked_compare_exchange:
    mov eax, [esp + 4]
    lock cmpxchg [ecx], edx
    ret 4

; LONG InterlockedDecrement(PLONG Addend) -> new value
xbox_interlocked_decrement:
    mov eax, -1
    lock xadd [ecx], eax
    dec eax
    ret

; LONG InterlockedIncrement(PLONG Addend) -> new value
xbox_interlocked_increment:
    mov eax, 1
    lock xadd [ecx], eax
    inc eax
    ret

; LONG InterlockedExchange(PLONG Target, LONG Value) -> old value
xbox_interlocked_exchange:
    mov eax, edx
    xchg [ecx], eax
    ret

; LONG InterlockedExchangeAdd(PLONG Addend, LONG Value) -> old value
xbox_interlocked_exchange_add:
    mov eax, edx
    lock xadd [ecx], eax
    ret
