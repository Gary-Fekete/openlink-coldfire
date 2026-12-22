/*
 * Start-up for the MCF52233 on the M52233DEMO board.
 *
 * Flash layout at the start of the image:
 *   0x000-0x3FF  exception vector table (256 entries)
 *   0x400-0x417  flash configuration field, loaded into the flash module
 *                at every reset
 *   0x418-       code
 */

    .section .vectors, "ax"
    .global _vectors
_vectors:
    .long   _stack_top          /* 0: initial stack pointer */
    .long   _start              /* 1: initial program counter */
    .rept   254
    .long   _fault_handler      /* everything else: record it and stop */
    .endr

/*
 * Flash configuration field. These words are data, not code: ordinary
 * code must never be placed here. In particular the value 0x4AC8 in the
 * low half of the last word secures the chip and disables the debug port.
 */
    .section .cfmconfig, "a"
    .long   0x00000000          /* 0x400: backdoor key, high */
    .long   0x00000000          /* 0x404: backdoor key, low */
    .long   0x00000000          /* 0x408: CFMPROT - no sector write-protected */
    .long   0x00000000          /* 0x40C: CFMSACC - no sector supervisor-only */
    .long   0x00000000          /* 0x410: CFMDACC - no sector data-only */
    .long   0x00000000          /* 0x414: CFMSEC  - not secured, no backdoor key */

    .section .text.startup, "ax"
    .global _start
    .global _fault_handler
_start:
    move.w  #0x2700, %sr            /* supervisor mode, interrupts masked */

    move.l  #0x40000001, %d0        /* peripherals at 0x40000000, valid */
    move.l  %d0, 0x40000000

    move.l  #_vectors, %d0
    movec   %d0, %vbr

    /* SRAM at 0x20000000: valid, and reachable by the Ethernet
     * controller's own bus master (SPV) */
    move.l  #0x20000221, %d0
    movec   %d0, %rambar

    move.l  #_stack_top, %sp

    /* Copy initialised data from flash to RAM */
    lea     _data_load, %a0
    lea     _data_start, %a1
    lea     _data_end, %a2
1:  cmp.l   %a1, %a2
    beq     2f
    move.l  (%a0)+, (%a1)+
    bra     1b

    /* Clear .bss */
2:  lea     _bss_start, %a0
    lea     _bss_end, %a1
    clr.l   %d0
3:  cmp.l   %a0, %a1
    beq     4f
    move.l  %d0, (%a0)+
    bra     3b

4:  jsr     main
5:  halt
    bra     5b

/*
 * Any exception or unexpected interrupt: keep the evidence where a
 * debugger can read it, then stop. The first word of the exception frame
 * holds the format, the vector number (bits 25-18) and the status
 * register; the second is the program counter.
 */
_fault_handler:
    move.l  (%sp), %d0
    move.l  %d0, g_fault_frame
    move.l  4(%sp), %d0
    move.l  %d0, g_fault_pc
6:  halt
    bra     6b
