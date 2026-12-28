/* SPDX-License-Identifier: BSD-2-Clause-Patent */
ENTRY(start)
PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    . = 0x80010000;
    .text : { KEEP(*(.text.entry)) *(.text .text.*) } :text
    .rodata : { *(.rodata .rodata.*) } :text
    ASSERT(. <= 0x80016000, "text and constants exceed 24 KiB")
    . = 0x80016000;
    .data : { *(.data .data.*) } :data
    ASSERT(. <= 0x80018000, "initialized data exceeds 8 KiB")
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) } :data
    /DISCARD/ : { *(.comment .eh_frame .note.*) }
}
ASSERT(start == 0x80010000, "start must be the entry point")
ASSERT(. <= 0x80020000, "data plus BSS exceeds 40 KiB")
