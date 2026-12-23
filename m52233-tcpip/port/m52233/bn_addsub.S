/*
 * Addition and subtraction of 256-bit numbers for the ColdFire (see
 * stack/crypto.h for what each routine computes). The numbers are eight
 * 32-bit limbs, least significant first.
 *
 * In C the carry from one limb to the next has to be found by comparing
 * the sum with what went in, twice per limb. The processor keeps it in
 * its X flag: ADDX and SUBX add or subtract two registers and the flag,
 * and set it again. A limb is then load, load, ADDX, store. MOVE, MOVEQ
 * and AND leave the X flag alone, which is what lets the chain run on
 * through them.
 *
 * Nothing here branches, and every routine does the same work whatever
 * the numbers are: where a subtraction is to happen or not, the number
 * subtracted is ANDed with a mask of all ones or all zeros.
 *
 * Checked against the C versions on the chip, with random and extreme
 * numbers, by the benchmark firmware (port/m52233/asm_check.c).
 *
 * d0, d1, a0 and a1 are free to use; anything else is saved.
 */

    .text

/* X = 0 (d0 becomes zero) */
.macro CLEAR_X
    sub.l   %d0,%d0
.endm

/* d0 = the X flag, 0 or 1 */
.macro X_TO_D0
    moveq   #0,%d0
    addx.l  %d0,%d0
.endm

/* ------------------------------------------------------------------ */
/* uint32_t crypto_add256(uint32_t r[8], const uint32_t a[8],          */
/*                        const uint32_t b[8]);    returns the carry   */
/* uint32_t crypto_sub256(...);                    returns the borrow  */
/* r may be a or b                                                     */
/* ------------------------------------------------------------------ */

.macro ADDSUB256 name, op
    .globl  \name
    .type   \name,@function
\name:
    move.l  %a2,-(%sp)
    move.l  (8,%sp),%a2         | r
    move.l  (12,%sp),%a0        | a
    move.l  (16,%sp),%a1        | b
    CLEAR_X
  .irp i,0,1,2,3,4,5,6,7
    move.l  (4*\i,%a0),%d0
    move.l  (4*\i,%a1),%d1
    \op     %d1,%d0
    move.l  %d0,(4*\i,%a2)
  .endr
    X_TO_D0
    move.l  (%sp)+,%a2
    rts
    .size   \name, .-\name
.endm

    ADDSUB256 crypto_add256, addx.l
    ADDSUB256 crypto_sub256, subx.l

/* ------------------------------------------------------------------ */
/* uint32_t crypto_addsmall256(uint32_t r[8], uint32_t v);             */
/* uint32_t crypto_subsmall256(uint32_t r[8], uint32_t v);             */
/* r += v or r -= v; returns the carry or borrow                       */
/* ------------------------------------------------------------------ */

.macro SMALL256 name, op, opx
    .globl  \name
    .type   \name,@function
\name:
    move.l  (4,%sp),%a0         | r
    move.l  (8,%sp),%d1         | v
    move.l  (%a0),%d0
    \op     %d1,%d0             | the first limb sets the X flag
    move.l  %d0,(%a0)
    moveq   #0,%d1
  .irp i,1,2,3,4,5,6,7
    move.l  (4*\i,%a0),%d0
    \opx    %d1,%d0             | the others pass it on
    move.l  %d0,(4*\i,%a0)
  .endr
    X_TO_D0
    rts
    .size   \name, .-\name
.endm

    SMALL256 crypto_addsmall256, add.l, addx.l
    SMALL256 crypto_subsmall256, sub.l, subx.l

/* ------------------------------------------------------------------ */
/* void crypto_modfix256(uint32_t r[8], uint32_t top,                  */
/*                       const uint32_t m[8]);                         */
/* The number top:r (top is 0 or 1, the bit above r) is below 2m:      */
/* subtract m once if it is not below m                                */
/* ------------------------------------------------------------------ */

    .globl  crypto_modfix256
    .type   crypto_modfix256,@function
crypto_modfix256:
    move.l  %d2,-(%sp)
    move.l  (8,%sp),%a0         | r
    move.l  (16,%sp),%a1        | m
    | would r - m borrow? The difference itself is not kept.
    CLEAR_X
  .irp i,0,1,2,3,4,5,6,7
    move.l  (4*\i,%a0),%d0
    move.l  (4*\i,%a1),%d1
    subx.l  %d1,%d0
  .endr
    moveq   #0,%d2
    addx.l  %d2,%d2             | 1 if r < m
    eori.l  #1,%d2              | 1 if r >= m
    or.l    (12,%sp),%d2        | or if the bit above r is set
    neg.l   %d2                 | all ones: subtract m; zero: leave r as it is
    CLEAR_X
  .irp i,0,1,2,3,4,5,6,7
    move.l  (4*\i,%a1),%d1
    and.l   %d2,%d1
    move.l  (4*\i,%a0),%d0
    subx.l  %d1,%d0
    move.l  %d0,(4*\i,%a0)
  .endr
    move.l  (%sp)+,%d2
    rts
    .size   crypto_modfix256, .-crypto_modfix256

/* ------------------------------------------------------------------ */
/* void crypto_addif256(uint32_t r[8], const uint32_t m[8],            */
/*                      uint32_t yes);                                 */
/* r += m if yes is 1, nothing if it is 0 (the carry is dropped)       */
/* ------------------------------------------------------------------ */

    .globl  crypto_addif256
    .type   crypto_addif256,@function
crypto_addif256:
    move.l  %d2,-(%sp)
    move.l  (8,%sp),%a0         | r
    move.l  (12,%sp),%a1        | m
    move.l  (16,%sp),%d2
    neg.l   %d2                 | all ones or zero
    CLEAR_X
  .irp i,0,1,2,3,4,5,6,7
    move.l  (4*\i,%a1),%d1
    and.l   %d2,%d1
    move.l  (4*\i,%a0),%d0
    addx.l  %d1,%d0
    move.l  %d0,(4*\i,%a0)
  .endr
    move.l  (%sp)+,%d2
    rts
    .size   crypto_addif256, .-crypto_addif256

/* ------------------------------------------------------------------ */
/* uint32_t crypto_redc_p256(uint32_t r[8], const uint32_t t[16]);     */
/* Montgomery reduction for the P-256 prime; returns the bit above r.  */
/* r is not t                                                          */
/* ------------------------------------------------------------------ */

/*
 * See crypto_redc_p256_c() in stack/crypto.c for why this works. Limb i
 * of t + q * p is
 *
 *     t[i] + q[i-8] - q[i-7] + q[i-6] + q[i-3] - q[i]      (+ carry)
 *
 * (q[k] is zero outside 0..7). In limbs 0 to 7 the low 32 bits of all but
 * the last term are q[i]; in limbs 8 to 15 they are limb i - 8 of the
 * result. The limb and its carry, which can be negative, are the signed
 * 64-bit number d1:d0.
 *
 * t in a0, r in a1, q on the stack, d2 zero.
 */
    .equ    P256_FRAME, 36          | q[8], then d2

/* add or subtract the limb at offset off from register base */
.macro PLUS off, base
    add.l   (\off,\base),%d0
    addx.l  %d2,%d1
.endm

.macro MINUS off, base
    sub.l   (\off,\base),%d0
    subx.l  %d2,%d1
.endm

.macro P256_LIMB i
    move.l  %d1,%d0                 | what carried from the limb below
    add.l   %d1,%d1                 | its sign into the X flag
    subx.l  %d1,%d1                 | d1 = 0 or -1: the carry is now d1:d0
    PLUS    4*\i, %a0               | t[i]
  .if \i >= 8
    PLUS    4*(\i-8), %sp           | q[i-8]
  .endif
  .if (\i >= 6) && (\i <= 13)
    PLUS    4*(\i-6), %sp           | q[i-6]
  .endif
  .if (\i >= 3) && (\i <= 10)
    PLUS    4*(\i-3), %sp           | q[i-3]
  .endif
  .if (\i >= 7) && (\i <= 14)
    MINUS   4*(\i-7), %sp           | q[i-7]
  .endif
  .if \i < 8
    move.l  %d0,(4*\i,%sp)          | q[i]
  .else
    move.l  %d0,(4*(\i-8),%a1)      | r[i-8]
  .endif
.endm

    .globl  crypto_redc_p256
    .type   crypto_redc_p256,@function
crypto_redc_p256:
    lea     (-P256_FRAME,%sp),%sp
    move.l  %d2,(32,%sp)
    move.l  (P256_FRAME+4,%sp),%a1  | r
    move.l  (P256_FRAME+8,%sp),%a0  | t
    moveq   #0,%d2
    moveq   #0,%d1
  .irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    P256_LIMB \i
  .endr
    move.l  %d1,%d0                 | what carried out of limb 15: 0 or 1
    | q depends on secret numbers: do not leave it on the stack
  .irp i,0,1,2,3,4,5,6,7
    move.l  %d2,(4*\i,%sp)
  .endr
    move.l  (32,%sp),%d2
    lea     (P256_FRAME,%sp),%sp
    rts
    .size   crypto_redc_p256, .-crypto_redc_p256
