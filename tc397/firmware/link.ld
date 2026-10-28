/* SPDX-License-Identifier: MIT */
OUTPUT_FORMAT("elf32-tricore")
ENTRY(_start)
MEMORY {
    FLASH (rx) : ORIGIN = 0x80000000, LENGTH = 3M
    RAM (rwx) : ORIGIN = 0x70000000, LENGTH = 240K
}
SECTIONS {
    .text : { KEEP(*(.text.start)) *(.text*) *(.rodata*) } > FLASH
    .data : { *(.data*) *(.sdata*) } > RAM AT > FLASH
    .bss (NOLOAD) : { *(.bss*) *(.sbss*) *(COMMON) } > RAM
    /DISCARD/ : { *(.comment) *(.note*) }
}
