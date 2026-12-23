/*
 * Linker script for the MCF52233 on the M52233DEMO board.
 *
 *   Flash: 0x00000000 - 0x0003FFFF (256 KB)
 *   SRAM:  0x20000000 - 0x20007FFF (32 KB)
 */

MEMORY
{
    flash (rx)  : ORIGIN = 0x00000000, LENGTH = 256K
    sram  (rwx) : ORIGIN = 0x20000000, LENGTH = 32K
}

ENTRY(_start)

_stack_top = ORIGIN(sram) + LENGTH(sram);
/* 2 KB unless the build asks for more (-Wl,--defsym=STACK_SIZE=...);
 * checked against the end of .bss below */
_stack_size = DEFINED(STACK_SIZE) ? STACK_SIZE : 0x800;

SECTIONS
{
    /* Exception vectors: exactly 0x000-0x3FF */
    .vectors :
    {
        KEEP(*(.vectors))
    } > flash

    /* Flash configuration field: exactly 0x400-0x417 */
    .cfmconfig 0x400 :
    {
        KEEP(*(.cfmconfig))
    } > flash

    ASSERT(SIZEOF(.vectors) == 0x400, "the vector table must be 256 entries")
    ASSERT(SIZEOF(.cfmconfig) == 0x18, "the flash configuration field must be 24 bytes")

    .text :
    {
        . = ALIGN(4);
        *(.text.startup)
        *(.text)
        *(.text.*)
        *(.rodata)
        *(.rodata.*)
        . = ALIGN(4);
    } > flash

    .data :
    {
        . = ALIGN(4);
        _data_start = .;
        *(.data)
        *(.data.*)
        . = ALIGN(4);
        _data_end = .;
    } > sram AT > flash

    _data_load = LOADADDR(.data);

    .bss (NOLOAD) :
    {
        . = ALIGN(16);
        _bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)
        . = ALIGN(4);
        _bss_end = .;
    } > sram

    ASSERT(_bss_end + _stack_size <= _stack_top, "RAM is full: no room left for the stack")

    /DISCARD/ : { *(.eh_frame) *(.comment) }
}
