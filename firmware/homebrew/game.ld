/* SPDX-License-Identifier: GPL-2.0-or-later */
OUTPUT_FORMAT(elf32-i386)
ENTRY(game_main)

SECTIONS
{
    . = 0x01001000;
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
    }

    .unsupported (NOLOAD) : {
        *(.data .data.* .bss .bss.* COMMON .got .got.*)
    }

    /DISCARD/ : { *(.comment .note* .eh_frame* .llvm_addrsig) }
}

ASSERT(game_main == 0x01001000, "Flux Rail entry must start the text section")
ASSERT(SIZEOF(.unsupported) == 0, "Flux Rail must keep writable state on its stack")
ASSERT(SIZEOF(.text) <= 0xF000, "Flux Rail text overlaps its XBE import table")
