/* SPDX-License-Identifier: BSD-2-Clause-Patent */
ENTRY(start)
SECTIONS
{
    . = 0x80010000;
    .text : { KEEP(*(.text.entry)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) }
    /DISCARD/ : { *(.comment .eh_frame .note.*) }
}
ASSERT(start == 0x80010000, "start must be the entry point")
ASSERT(. <= 0x80018000, "image exceeds 32 KiB")
