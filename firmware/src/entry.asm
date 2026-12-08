; SPDX-License-Identifier: GPL-2.0-or-later
;
; Coppermine firmware: reset vector and mode switch.
;
; Written from public x86 architecture documentation (Intel SDM Vol. 3,
; "Processor Management and Initialization"). Nothing here is derived from
; Microsoft or NVIDIA firmware.
;
; After reset the CPU runs in 16-bit real mode with CS.base = 0xFFFF0000 and
; IP = 0xFFF0, so the first instruction is fetched from physical 0xFFFFFFF0,
; which is the last 16 bytes of the flash image. From there we:
;   1. load a flat GDT and enter 32-bit protected mode,
;   2. load flat data segments,
;   3. run the pre-RAM stage (src/mem/preram.asm), which brings up and
;      checks memory using only ROM and CPU registers,
;   4. only then set up a stack in RAM, copy .data, zero .bss,
;   5. call fw_main(qualified_mib) in C.

CODE_SEL equ 0x08
DATA_SEL equ 0x10

; linker.ld places .entry16 at 0xFFFFFE00. In real mode CS.base is
; 0xFFFF0000, so the section starts at CS offset 0xFE00. Keep these in sync.
ENTRY16_CS_OFFSET equ 0xFE00

extern fw_main
extern preram_entry
extern __stack_top
extern __data_load, __data_start, __data_end
extern __bss_start, __bss_end

; ---------------------------------------------------------------------------
; 16-bit code: runs in the top 64 KiB, addressed relative to CS.base.
; ---------------------------------------------------------------------------
section .entry16 progbits alloc exec nowrite align=16
bits 16

global entry16
entry16:
    cli
    cld

    ; The GDT descriptor lives in ROM; address it through CS.
    o32 lgdt [cs:ENTRY16_CS_OFFSET + (gdt_desc - entry16)]

    mov eax, cr0
    or  eax, 1                      ; CR0.PE
    mov cr0, eax

    ; Far jump loads CS with the flat 32-bit code segment.
    jmp dword CODE_SEL:entry32

align 8
%macro FLAT_GDT 0
    dq 0x0000000000000000
    dq 0x00CF9B000000FFFF           ; 0x08: flat code
    dq 0x00CF93000000FFFF           ; 0x10: flat data
%endmacro
gdt:
    FLAT_GDT
gdt_end:

gdt_desc:
    dw gdt_end - gdt - 1
    dd gdt

; ---------------------------------------------------------------------------
; 32-bit entry.
; ---------------------------------------------------------------------------
section .text.entry32 progbits alloc exec nowrite align=16
bits 32

entry32:
    mov ax, DATA_SEL
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax

    ; Nothing may touch RAM before the pre-RAM stage has qualified it.
    jmp preram_entry

; The pre-RAM stage jumps back here with EBX = qualified RAM in MiB.
global preram_done
preram_done:
    mov esp, __stack_top

    ; Copy initialised data from flash to RAM.
    mov esi, __data_load
    mov edi, __data_start
    mov ecx, __data_end
    sub ecx, edi
    rep movsb

    ; Zero .bss.
    xor eax, eax
    mov edi, __bss_start
    mov ecx, __bss_end
    sub ecx, edi
    rep stosb

    lgdt [runtime_gdt_desc]

    push ebx                ; fw_main(uint32_t qualified_mib)
    call fw_main

.halt:
    cli
    hlt
    jmp .halt

; ---------------------------------------------------------------------------
; Reset vector: the linker places this at 0xFFFFFFF0.
; ---------------------------------------------------------------------------
section .reset progbits alloc exec nowrite
bits 16

global reset_vector
reset_vector:
    jmp near entry16
    times 16 - ($ - reset_vector) db 0xFF   ; fill to the end of the address space

; GNU ld gives an empty output section a load address equal to its RAM
; address, which would make objcopy emit a 4 GiB image. This word keeps
; .data non-empty so its load address always lands in flash.
section .data
align 8
runtime_gdt:
    FLAT_GDT
global xbe_fs_descriptor
xbe_fs_descriptor:
    times 17 dq 0                  ; 0x18 onward: initial and worker title FS
runtime_gdt_end:
runtime_gdt_desc:
    dw runtime_gdt_end - runtime_gdt - 1
    dd runtime_gdt

global fw_data_marker
fw_data_marker:
    dd 0x58424F58                   ; "XOBX"

section .note.GNU-stack noalloc noexec nowrite progbits
