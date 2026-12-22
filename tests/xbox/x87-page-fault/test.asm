; SPDX-License-Identifier: GPL-2.0-or-later
;
; Standalone Coppermine x87 restart test. Assemble with
; nasm -f bin test.asm -o coppermine-firmware.bin
; and boot in a disposable build directory with no disc, Hard FPU on
; and launcher.show_on_start disabled. Check firmware.log for PASS.
;
; Every fixture starts with an empty x87 stack and takes a real #PF
; while three results are live. The handler maps the page and retries.
; The branch after each access forces a fresh translation block to
; consume the values. Failure letters identify the faulting operation.

bits 16
org 0xfffc0000
times 0x30000 db 0
start:
    cli
    cld
    o32 lgdt [cs:gd - start]
    mov eax, cr0
    and eax, ~12                   ; clear TS and EM
    or eax, 3                      ; protected mode, MP
    mov cr0, eax
    jmp dword 8:run

align 8
gdt:
    dq 0, 0x00cf9b000000ffff, 0x00cf93000000ffff
gd:
    dw 23
    dd gdt
idt:
    times 14 dq 0
    dw page_fault - start, 8, 0x8e00, 0xffff
idtr:
    dw 15 * 8 - 1
    dd idt
control: dw 0x023f                 ; double precision
small:   dd 1.5
large:   dd 6.0

bits 32
page_fault:
    mov eax, cr2
    cmp eax, edi
    jne fail
    inc ebx
    mov dword [0x2004], 0x400083
    add esp, 4                     ; discard error code
    iretd

%macro prepare 1
    mov cl, %1
    mov dword [0x2004], 0x400082
    invlpg [edi]
    xor ebx, ebx
    fld dword [small]
    fld dword [large]
    fsub st0, st1
    fldz
%endmacro

%macro expect 1
    fstp dword [esp]
    cmp dword [esp], %1
    jne fail
%endmacro

%macro check 0
    cmp ebx, 1
    jne fail
    expect 0
    expect 0x40900000              ; 4.5
    expect 0x3fc00000              ; 1.5
%endmacro

run:
    mov ax, 16
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x100000
    fninit
    fldcw [control]
    lidt [idtr]

    ; Identity map the first 4 MiB and the reset ROM with large pages.
    mov edi, 0x2000
    mov ecx, 1024
    xor eax, eax
    rep stosd
    mov dword [0x2000], 0x83
    mov dword [0x2ffc], 0xffc00083
    mov eax, cr4
    or eax, 0x10                   ; PSE
    mov cr4, eax
    mov eax, 0x2000
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000             ; PG
    mov cr0, eax
    mov edi, 0x400000

    prepare 'L'
    mov edx, [edi]
    jmp after_load
after_load:
    check

    prepare 'S'
    mov [edi], edx
    jmp after_store
after_store:
    check

    prepare 'F'
    fstp dword [edi]
    jmp after_pop
after_pop:
    cmp ebx, 1
    jne fail
    cmp dword [edi], 0
    jne fail
    expect 0x40900000
    expect 0x3fc00000
    mov al, 'P'
    out 0xe9, al
    mov al, 'A'
    out 0xe9, al
    mov al, 'S'
    out 0xe9, al
    out 0xe9, al
    jmp done
fail:
    mov al, cl
    out 0xe9, al
    mov al, '!'
    out 0xe9, al
done:
    mov al, 10
    out 0xe9, al
halt:
    hlt
    jmp halt

times 0x3fff0 - ($ - $$) db 0xff
bits 16
    jmp near start
times 0x40000 - ($ - $$) db 0xff
