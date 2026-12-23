/*
 * The inner routines of the public-key cryptography (see stack/crypto.h),
 * written for the ColdFire's EMAC unit.
 *
 * The ColdFire has no instruction that gives the 64-bit product of two
 * 32-bit numbers, so in C a limb product is put together from four
 * 16 x 16 multiplications and a dozen additions with carries. The EMAC
 * multiplies two 16-bit halves of two registers and adds the product to a
 * 48-bit accumulator in one clock cycle, and it has four accumulators.
 *
 * How the numbers are multiplied here: column by column. Column k of a
 * product is the sum of all a[i] * b[j] with i + j = k, plus what carried
 * out of column k - 1; its low 32 bits are limb k of the result. Each
 * a[i] * b[j] is four 16 x 16 products, which go to three accumulators
 * by their weight within the column:
 *
 *     X   low  x low                       weight 1
 *     Y   low  x high and high x low       weight 2^16
 *     Z   high x high                      weight 2^32
 *
 * At the end of a column, X + Y * 2^16 + carry is worked out in the data
 * registers: its low 32 bits are the limb, the rest is the carry. Z is
 * left alone: it has the weight of the next column's X and becomes it.
 * So the three roles rotate through ACC0, ACC1 and ACC2 from column to
 * column, and X and Y are cleared when they have been read.
 *
 * Nothing can overflow: a column has at most 9 limb products (17 when the
 * reduction adds its own), so X stays below 2^37 and Y below 2^38 in
 * accumulators of 48 bits, and the carry stays below 2^23.
 *
 * Unsigned integer mode (MACSR = 0x40) is set on entry by each routine.
 * The accumulators and MACSR are not saved: nothing else in the firmware
 * uses the EMAC, and the firmware has no interrupt handlers. Code that
 * adds either must save and restore them (reference manual, 4.3.1.2).
 *
 * No instruction here takes a time that depends on the numbers, and there
 * are no branches at all.
 *
 * Checked against the C versions with random and extreme numbers on the
 * chip itself: "make flash-bench" (port/m52233/asm_check.c does the
 * comparing). It cannot be checked under QEMU: qemu-m68k 11.2 computes other
 * products for the same instructions (it takes the operands as signed in
 * the mode the manual and the chip call unsigned).
 *
 * Registers: d0, d1 the two limbs being multiplied; d2 the carry;
 * d3-d6 scratch at the end of a column; d7 zero.
 */

    .text

/* The four 16 x 16 products of d0 and d1 */
.macro MACS x, y, z
    mac.w   %d0l,%d1l,%acc\x
    mac.w   %d0l,%d1u,%acc\y
    mac.w   %d0u,%d1l,%acc\y
    mac.w   %d0u,%d1u,%acc\z
.endm

/*
 * The upper 16 bits of the accumulators are read through two registers.
 * On the MCF52233 they are laid out
 *
 *     ACCext01 = ACC1's upper bits : ACC0's upper bits
 *     ACCext23 = ACC3's upper bits : ACC2's upper bits
 *
 * which is the other way round from figures 4-5 and 4-6 of the reference
 * manual (rev. 7). Found by trying it on the chip: the benchmark firmware
 * records what each accumulator's overflow does to the two registers.
 */

/* reg = the upper 16 bits of 48-bit accumulator n, as a number */
.macro EXT_LOW n, reg
  .if \n == 1
    move.l  %accext01,\reg
    clr.w   \reg
    swap    \reg
  .else
    .if \n == 0
    move.l  %accext01,\reg
    .else
    move.l  %accext23,\reg
    .endif
    and.l   #0xffff,\reg
  .endif
.endm

/* reg = the upper 16 bits of accumulator n, in the upper half of reg
 * (the lower half holds something else and is overwritten by the caller) */
.macro EXT_HIGH n, reg
  .if \n == 1
    move.l  %accext01,\reg
  .else
    .if \n == 0
    move.l  %accext01,\reg
    .else
    move.l  %accext23,\reg
    .endif
    swap    \reg
  .endif
.endm

/* d3 = the low 32 bits of the column as it stands; nothing is changed */
.macro COLUMN_PEEK x, y
    move.l  %acc\x,%d3
    move.l  %acc\y,%d4
    swap    %d4
    clr.w   %d4
    add.l   %d4,%d3
    add.l   %d2,%d3
.endm

/* d5:d3 = X + Y * 2^16 + carry. The X flag is left as the last addition
 * set it, so a further "add.l ...,%d3 ; addx.l %d7,%d5" may follow. */
.macro COLUMN_SUM x, y
    move.l  %acc\x,%d3
    move.l  %acc\y,%d4
    EXT_LOW  \x,%d5
    EXT_HIGH \y,%d6
    swap    %d4                 | d4 = low half of Y << 16 | high half of Y
    move.w  %d4,%d6             | d6 = bits 16 to 47 of Y: what Y adds above 2^32
    clr.w   %d4                 | d4 = what Y adds below 2^32
    add.l   %d4,%d3
    addx.l  %d6,%d5
    add.l   %d2,%d3
    addx.l  %d7,%d5
.endm

/* The column is done: its upper part is the carry, X and Y start again */
.macro COLUMN_DONE x, y
    move.l  %d5,%d2
    move.l  %d7,%acc\x
    move.l  %d7,%acc\y
.endm

/* Which accumulators are X, Y and Z in column k: run "\op k, x, y, z" */
.macro WITH_ROLES op, k
  .if (\k % 3) == 0
    \op \k, 0, 1, 2
  .else
    .if (\k % 3) == 1
    \op \k, 2, 0, 1
    .else
    \op \k, 1, 2, 0
    .endif
  .endif
.endm

.macro EMAC_START
    moveq   #0,%d7
    moveq   #0,%d2
    move.l  #0x40,%macsr        | unsigned, integer, no saturation
    move.l  %d7,%acc0
    move.l  %d7,%acc1
    move.l  %d7,%acc2
.endm

/* ------------------------------------------------------------------ */
/* void crypto_mul256(uint32_t r[16], const uint32_t a[8],             */
/*                    const uint32_t b[8]);        r is not a or b     */
/* ------------------------------------------------------------------ */

/* All a[i] * b[k - i] of column k; a in a0, b in a1 */
.macro MUL_COLUMN k, x, y, z
  .irp i,0,1,2,3,4,5,6,7
    .if (\k - \i >= 0) && (\k - \i <= 7)
    move.l  (4*\i,%a0),%d0
    move.l  (4*(\k-\i),%a1),%d1
    MACS    \x, \y, \z
    .endif
  .endr
    COLUMN_SUM  \x, \y
    move.l  %d3,(4*\k,%a2)
    COLUMN_DONE \x, \y
.endm

    .globl  crypto_mul256
    .type   crypto_mul256,@function
crypto_mul256:
    lea     (-28,%sp),%sp
    movem.l %d2-%d7/%a2,(%sp)
    move.l  (32,%sp),%a2        | r
    move.l  (36,%sp),%a0        | a
    move.l  (40,%sp),%a1        | b
    EMAC_START
  .irp k,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14
    WITH_ROLES MUL_COLUMN, \k
  .endr
    | limb 15: what is left, in the X of a column 15 (ACC0) and the carry
    move.l  %acc0,%d3
    add.l   %d2,%d3
    move.l  %d3,(60,%a2)
    movem.l (%sp),%d2-%d7/%a2
    lea     (28,%sp),%sp
    rts
    .size   crypto_mul256, .-crypto_mul256

/* ------------------------------------------------------------------ */
/* void crypto_sqr256(uint32_t r[16], const uint32_t a[8]);            */
/* r = a * a; r is not a                                               */
/* ------------------------------------------------------------------ */

/*
 * In a square every product a[i] * a[j] with i and j different comes
 * twice. The EMAC can add a product shifted left by one bit ("<<"), so
 * such a pair is multiplied once and counted twice: 36 limb products
 * instead of 64. Of a limb's own square, low x high comes twice as well.
 */
.macro MACS_TWICE x, y, z
    mac.w   %d0l,%d1l,<<,%acc\x
    mac.w   %d0l,%d1u,<<,%acc\y
    mac.w   %d0u,%d1l,<<,%acc\y
    mac.w   %d0u,%d1u,<<,%acc\z
.endm

.macro MACS_SQUARE x, y, z
    mac.w   %d0l,%d0l,%acc\x
    mac.w   %d0l,%d0u,<<,%acc\y
    mac.w   %d0u,%d0u,%acc\z
.endm

/* a in a0 */
.macro SQR_COLUMN k, x, y, z
  .irp i,0,1,2,3,4,5,6,7
    .if (\k - \i <= 7) && (\i < \k - \i)
    move.l  (4*\i,%a0),%d0
    move.l  (4*(\k-\i),%a0),%d1
    MACS_TWICE \x, \y, \z
    .endif
    .if 2 * \i == \k
    move.l  (4*\i,%a0),%d0
    MACS_SQUARE \x, \y, \z
    .endif
  .endr
    COLUMN_SUM  \x, \y
    move.l  %d3,(4*\k,%a2)
    COLUMN_DONE \x, \y
.endm

    .globl  crypto_sqr256
    .type   crypto_sqr256,@function
crypto_sqr256:
    lea     (-28,%sp),%sp
    movem.l %d2-%d7/%a2,(%sp)
    move.l  (32,%sp),%a2        | r
    move.l  (36,%sp),%a0        | a
    EMAC_START
  .irp k,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14
    WITH_ROLES SQR_COLUMN, \k
  .endr
    move.l  %acc0,%d3           | limb 15, as in crypto_mul256
    add.l   %d2,%d3
    move.l  %d3,(60,%a2)
    movem.l (%sp),%d2-%d7/%a2
    lea     (28,%sp),%sp
    rts
    .size   crypto_sqr256, .-crypto_sqr256

/* ------------------------------------------------------------------ */
/* uint32_t crypto_addmul256(uint32_t r[8], const uint32_t a[8],       */
/*                           uint32_t v);                              */
/* r += a * v, returns the limb that carries out                       */
/* ------------------------------------------------------------------ */

/* a in a0, r in a2, v in d1 */
.macro ADDMUL_COLUMN k, x, y, z
    move.l  (4*\k,%a0),%d0
    MACS    \x, \y, \z
    COLUMN_SUM  \x, \y
    add.l   (4*\k,%a2),%d3
    addx.l  %d7,%d5
    move.l  %d3,(4*\k,%a2)
    COLUMN_DONE \x, \y
.endm

    .globl  crypto_addmul256
    .type   crypto_addmul256,@function
crypto_addmul256:
    lea     (-28,%sp),%sp
    movem.l %d2-%d7/%a2,(%sp)
    move.l  (32,%sp),%a2        | r
    move.l  (36,%sp),%a0        | a
    EMAC_START
    move.l  (40,%sp),%d1        | v
  .irp k,0,1,2,3,4,5,6,7
    WITH_ROLES ADDMUL_COLUMN, \k
  .endr
    | what is left: the X of a column 8 (ACC1) and the carry
    move.l  %acc1,%d0
    add.l   %d2,%d0
    movem.l (%sp),%d2-%d7/%a2
    lea     (28,%sp),%sp
    rts
    .size   crypto_addmul256, .-crypto_addmul256

/* ------------------------------------------------------------------ */
/* uint32_t crypto_redc256(uint32_t r[8], const uint32_t t[16],        */
/*                         const uint32_t m[8], uint32_t m0inv);       */
/* Montgomery reduction, r = (t + q * m) / 2^256, returns the bit      */
/* above r. r is not t or m.                                           */
/* ------------------------------------------------------------------ */

/*
 * Column by column as well. Column k of t + q * m is t[k] plus all
 * q[j] * m[k - j]. For k below 8 the limb q[k] is still to be chosen: it
 * is whatever makes the column's low 32 bits zero, (column so far) * m0inv,
 * and q[k] * m[0] is then added. From column 8 on, the low 32 bits are
 * limb k - 8 of the result.
 *
 * q in a0 (on the stack), m in a1, t in a2, r in a3; m0inv at M0INV(sp).
 */
    .equ    REDC_FRAME, 64          | q[8], then d2-d7/a2-a3
    .equ    M0INV, REDC_FRAME + 16

.macro REDC_PRODUCTS k, x, y, z
  .irp i,0,1,2,3,4,5,6,7
    .if (\k - \i >= 1) && (\k - \i <= 7)
    move.l  (4*\i,%a0),%d0
    move.l  (4*(\k-\i),%a1),%d1
    MACS    \x, \y, \z
    .endif
  .endr
.endm

.macro REDC_LOW_COLUMN k, x, y, z
    REDC_PRODUCTS \k, \x, \y, \z
    COLUMN_PEEK \x, \y
    add.l   (4*\k,%a2),%d3
    mulu.l  (M0INV,%sp),%d3     | q[k]
    move.l  %d3,(4*\k,%a0)
    move.l  %d3,%d0
    move.l  (%a1),%d1
    MACS    \x, \y, \z
    COLUMN_SUM  \x, \y
    add.l   (4*\k,%a2),%d3      | the low 32 bits are now zero
    addx.l  %d7,%d5
    COLUMN_DONE \x, \y
.endm

.macro REDC_HIGH_COLUMN k, x, y, z
    REDC_PRODUCTS \k, \x, \y, \z
    COLUMN_SUM  \x, \y
    add.l   (4*\k,%a2),%d3
    addx.l  %d7,%d5
    move.l  %d3,(4*(\k-8),%a3)
    COLUMN_DONE \x, \y
.endm

    .globl  crypto_redc256
    .type   crypto_redc256,@function
crypto_redc256:
    lea     (-REDC_FRAME,%sp),%sp
    movem.l %d2-%d7/%a2-%a3,(32,%sp)
    move.l  (REDC_FRAME+4,%sp),%a3      | r
    move.l  (REDC_FRAME+8,%sp),%a2      | t
    move.l  (REDC_FRAME+12,%sp),%a1     | m
    move.l  %sp,%a0                     | q
    EMAC_START
  .irp k,0,1,2,3,4,5,6,7
    WITH_ROLES REDC_LOW_COLUMN, \k
  .endr
  .irp k,8,9,10,11,12,13,14,15
    WITH_ROLES REDC_HIGH_COLUMN, \k
  .endr
    move.l  %d2,%d0                     | what carried out of column 15
    | q depends on secret numbers: do not leave it on the stack
    move.l  %d7,(%sp)
    move.l  %d7,(4,%sp)
    move.l  %d7,(8,%sp)
    move.l  %d7,(12,%sp)
    move.l  %d7,(16,%sp)
    move.l  %d7,(20,%sp)
    move.l  %d7,(24,%sp)
    move.l  %d7,(28,%sp)
    movem.l (32,%sp),%d2-%d7/%a2-%a3
    lea     (REDC_FRAME,%sp),%sp
    rts
    .size   crypto_redc256, .-crypto_redc256
