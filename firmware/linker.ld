/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Coppermine firmware link layout.
 *
 * The flash chip is mapped so that its last byte sits at 0xFFFFFFFF; a
 * 256 KiB image therefore starts at 0xFFFC0000. Code and read-only data run
 * straight from flash. Writable data and the stack live in MiB 62, just
 * below the boot framebuffer at the top of a 64 MiB console, so
 * the low addresses used by standard XBE images and the run above them
 * (where titles take their main contiguous pool) remain one free block.
 */

OUTPUT_FORMAT("elf32-i386")
OUTPUT_ARCH(i386)
ENTRY(reset_vector)

MEMORY
{
    FLASH (rx)  : ORIGIN = 0xFFFC0000, LENGTH = 256K
    RAM   (rwx) : ORIGIN = 0x03E40000, LENGTH = 0x00080000
}

SECTIONS
{
    .text :
    {
        __text_start = .;
        *(.text.entry32)
        *(.text .text.*)
        *(.rodata .rodata.*)
        __text_end = .;
    } > FLASH =0xFF

    .data : AT(LOADADDR(.text) + SIZEOF(.text))
    {
        __data_start = .;
        *(.data .data.*)
        . = ALIGN(4);
        __data_end = .;
    } > RAM

    __data_load = LOADADDR(.data);

    /* RAM only. The load address is pinned to the RAM address so the
     * linker doesn't count .bss against the flash image. */
    .bss (NOLOAD) : AT(ADDR(.bss))
    {
        __bss_start = .;
        /* Only the public kernel image needs a second mapping in the
         * title's low address range. Allocator and tracing tables are
         * private to firmware; their functions access them directly. */
        *(.bss .bss.* COMMON)
        __kernel_data_end = .;
        *(.firmware_private)
        . = ALIGN(4);
        __bss_end = .;
    } > RAM

    /* 16-bit entry code must sit in the top 64 KiB (reachable from the
     * reset CS base of 0xFFFF0000). Put it just below the reset vector. */
    .entry16 0xFFFFFE00 :
    {
        *(.entry16)
    } > FLASH =0xFF

    .reset 0xFFFFFFF0 :
    {
        KEEP(*(.reset))     /* padded to 16 bytes in entry.asm */
    } > FLASH =0xFF

    /* The boot stack follows the actual globals. Release unused linker
     * headroom to the allocator instead of reserving it on every build. */
    __firmware_ram_start = ORIGIN(RAM);
    __stack_top = ALIGN(__bss_end, 4096) + 64K;
    ASSERT((__firmware_ram_start & 0xFFF) == 0 && (__stack_top & 0xFFF) == 0,
           "firmware RAM reservation must be page-aligned")
    ASSERT(__stack_top <= ORIGIN(RAM) + LENGTH(RAM) && __stack_top <= 0x03EC0000,
           "firmware globals and stack overlap the boot framebuffer")

    /DISCARD/ :
    {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
