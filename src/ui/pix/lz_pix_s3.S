/* ESP32-S3 vector (PIE) inner loops for lz_pix.c. Each works on 8 RGB565 pixels
 * per 128-bit register. Destinations are 16-byte aligned; lz_pix.c does the
 * uneven ends in C.
 *
 * Written for this project from the instruction descriptions in the ESP32-S3
 * Technical Reference Manual v1.8, chapter 1 (operation: 1.8, pipeline stages:
 * table 1.7-2). Two rules from there shape the code: the result of a load or a
 * multiply is ready two cycles later, so an unrelated instruction goes in
 * between; and additions saturate as signed 16 bit, so every sum stays below
 * 32768. The multiplies keep the low 16 bits of (a * b) >> SAR.
 *
 * FreeRTOS saves these registers (coprocessor 3) when tasks switch; SAR is part
 * of every task's context. */
#if defined(LZ_TARGET_TDECK) && defined(__XTENSA__)

    .section .iram1.lz_pix_s3, "ax"

    .macro FUNC name
    .align  4
    .global \name
    .type   \name, @function
\name:
    entry   a1, 32
    .endm

/* void lz_s3_fill(uint16_t *dst, const uint16_t *color, int blocks) */
    FUNC    lz_s3_fill
    ee.vldbc.16     q0, a3
    loopgtz a4, 1f
    ee.vst.128.ip   q0, a2, 16
1:  retw
    .size   lz_s3_fill, . - lz_s3_fill

/* void lz_s3_copy(uint16_t *dst, const uint16_t *src, int blocks)
 * Never touches a 16-byte block that holds no source pixel. */
    FUNC    lz_s3_copy
    extui   a5, a3, 0, 4
    bnez    a5, 3f
    srli    a5, a4, 1
    loopgtz a5, 1f
    ee.vld.128.ip   q0, a3, 16
    ee.vld.128.ip   q1, a3, 16
    ee.vst.128.ip   q0, a2, 16
    ee.vst.128.ip   q1, a2, 16
1:  bbci    a4, 0, 2f
    ee.vld.128.ip   q0, a3, 16
    ee.vst.128.ip   q0, a2, 16
2:  retw
3:  ee.ld.128.usar.ip q0, a3, 16
    srli    a5, a4, 1
    loopgtz a5, 4f
    ee.vld.128.ip   q1, a3, 16
    ee.vld.128.ip   q2, a3, 16
    ee.src.q.qup    q3, q0, q1          /* q3 = pixels, q0 = q1 */
    ee.src.q.qup    q4, q0, q2
    ee.vst.128.ip   q3, a2, 16
    ee.vst.128.ip   q4, a2, 16
4:  bbci    a4, 0, 5f
    ee.vld.128.ip   q1, a3, 16
    ee.src.q        q3, q0, q1
    ee.vst.128.ip   q3, a2, 16
5:  retw
    .size   lz_s3_copy, . - lz_s3_copy

/* void lz_s3_swap(uint16_t *px, int pairs_of_blocks): bytes of each pixel */
    FUNC    lz_s3_swap
    addi    a4, a2, 0
    loopgtz a3, 1f
    ee.vld.128.ip   q0, a2, 16
    ee.vld.128.ip   q1, a2, 16
    ee.vunzip.8     q0, q1              /* low bytes, high bytes */
    ee.vzip.8       q1, q0              /* high byte first */
    ee.vst.128.ip   q1, a4, 16
    ee.vst.128.ip   q0, a4, 16
1:  retw
    .size   lz_s3_swap, . - lz_s3_swap

/* void lz_s3_mixc(uint16_t *dst, const lz_vec_t *k, int blocks)
 * Constant colour, constant mix m (0..32): per channel (bg*(32-m) + fg*m) >> 5.
 * k: G mask, R mask (one bit higher than G: R<<6), 32-m, B mask, then per loop
 * fgG*m, fgR*m*2, fgB, m */
    FUNC    lz_s3_mixc
    ee.vld.128.ip   q4, a3, 16
    ee.vld.128.ip   q5, a3, 16
    ee.vld.128.ip   q6, a3, 16
    ee.vld.128.ip   q7, a3, 16
    ssai    5
    loopgtz a4, 1f
    ee.vld.128.ip   q0, a2, 0
    ee.vld.128.ip   q3, a3, 16          /* fgG*m */
    ee.vsr.32       q1, q0
    ee.andq         q2, q0, q4          /* G<<5 */
    ee.andq         q1, q1, q5          /* R<<6 */
    ee.vmul.u16     q2, q2, q6          /* G*(32-m) */
    ee.andq         q0, q0, q7          /* B */
    ee.vadds.s16    q2, q2, q3
    ee.vld.128.ip   q3, a3, 16          /* fgR*m*2 */
    ee.vmul.u16     q1, q1, q6          /* R*(32-m)*2 */
    ee.andq         q2, q2, q4          /* new G, in place */
    ee.vadds.s16    q1, q1, q3
    ee.vld.128.ip   q3, a3, 16          /* fgB */
    ee.andq         q1, q1, q5
    ee.vsubs.s16    q3, q3, q0
    ee.vsl.32       q1, q1              /* new R, in place */
    ee.orq          q2, q2, q1
    ee.vld.128.ip   q1, a3, -48         /* m */
    nop
    ee.vmul.s16     q3, q3, q1          /* (fgB-B)*m >> 5, rounds down */
    nop
    ee.vadds.s16    q3, q3, q0
    ee.orq          q2, q2, q3
    ee.vst.128.ip   q2, a2, 16
1:  retw
    .size   lz_s3_mixc, . - lz_s3_mixc

/* void lz_s3_tint(uint16_t *dst, const lz_vec_t *k, int blocks)
 * LVGL's translucent fill: per channel (fg*a + bg*(255-a)) / 255, rounded down.
 * x/255 = ((x+1)*257) >> 16 for all x < 65535; the +1 is in the constants.
 * k: G mask, R mask, 255-a, 257<<5, then per loop B mask, (255-a)<<5,
 * fgG*a+1, 2*(fgR*a+1), fgB*a+1, 257 */
    FUNC    lz_s3_tint
    ee.vld.128.ip   q4, a3, 16
    ee.vld.128.ip   q5, a3, 16
    ee.vld.128.ip   q6, a3, 16
    ee.vld.128.ip   q7, a3, 16
    ssai    5
    loopgtz a4, 1f
    ee.vld.128.ip   q0, a2, 0
    ee.vld.128.ip   q3, a3, 16          /* B mask */
    ee.vsr.32       q1, q0
    ee.andq         q2, q0, q4          /* G<<5 */
    ee.andq         q0, q0, q3          /* B */
    ee.andq         q1, q1, q5          /* R<<6 */
    ee.vld.128.ip   q3, a3, 16          /* (255-a)<<5 */
    ee.vmul.u16     q2, q2, q6          /* G*(255-a) */
    ee.vmul.u16     q1, q1, q6          /* R*(255-a)*2 */
    ee.vmul.u16     q0, q0, q3          /* B*(255-a) */
    ee.vld.128.ip   q3, a3, 16          /* fgG*a+1 */
    ssai    16
    ee.vadds.s16    q2, q2, q3
    ee.vld.128.ip   q3, a3, 16          /* 2*(fgR*a+1) */
    ee.vmul.u16     q2, q2, q7          /* G/255 << 5 */
    ee.vadds.s16    q1, q1, q3
    ee.vld.128.ip   q3, a3, 16          /* fgB*a+1 */
    ee.vmul.u16     q1, q1, q7          /* R/255 << 6 */
    ee.vadds.s16    q0, q0, q3
    ee.vld.128.ip   q3, a3, -80         /* 257 */
    ee.andq         q2, q2, q4
    ee.vmul.u16     q0, q0, q3          /* B/255 */
    ee.andq         q1, q1, q5
    ssai    5
    ee.orq          q2, q2, q0
    ee.vsl.32       q1, q1
    ee.orq          q2, q2, q1
    ee.vst.128.ip   q2, a2, 16
1:  retw
    .size   lz_s3_tint, . - lz_s3_tint

/* void lz_s3_blend(uint16_t *dst, const uint16_t *src, int src_step,
 *                  const uint16_t *mix, int mix_step, const lz_vec_t *k)  blocks in k[3]
 * Per pixel and channel bg + ((fg-bg)*m >> 5), m = 0..32 from mix (aligned).
 * A step is 16, or 0 to repeat one aligned vector. An aligned src is read up to
 * one block past its end. k: G mask, R mask, B mask, block count */
    FUNC    lz_s3_blend
    l32i    a8, a7, 48
    ee.vld.128.ip   q7, a7, 16
    ssai    5
    ee.ld.128.usar.xp q6, a3, a4
    loopgtz a8, 1f
    ee.vld.128.xp   q1, a3, a4
    ee.vld.128.ip   q3, a7, 16          /* R mask */
    ee.src.q.qup    q0, q6, q1          /* S */
    ee.vld.128.ip   q1, a2, 0           /* D */
    ee.vsr.32       q4, q0
    ee.vld.128.xp   q2, a5, a6          /* m */
    ee.vsr.32       q5, q1
    ee.andq         q4, q4, q3
    ee.andq         q5, q5, q3
    ee.vsubs.s16    q4, q4, q5
    ee.vmul.s16     q4, q4, q2
    nop
    ee.vadds.s16    q4, q4, q5
    ee.andq         q4, q4, q3
    ee.vld.128.ip   q3, a7, -16         /* B mask */
    ee.vsl.32       q4, q4              /* new R */
    ee.andq         q5, q0, q3
    ee.andq         q3, q1, q3
    ee.andq         q0, q0, q7
    ee.vsubs.s16    q5, q5, q3
    ee.andq         q1, q1, q7
    ee.vmul.s16     q5, q5, q2
    ee.vsubs.s16    q0, q0, q1
    ee.vadds.s16    q5, q5, q3          /* new B */
    ee.vmul.s16     q0, q0, q2
    ee.orq          q4, q4, q5
    ee.vadds.s16    q0, q0, q1
    ee.andq         q0, q0, q7          /* new G */
    ee.orq          q4, q4, q0
    ee.vst.128.ip   q4, a2, 16
1:  retw
    .size   lz_s3_blend, . - lz_s3_blend

/* void lz_s3_mask(uint16_t *mix, const uint8_t *mask, const lz_vec_t *k, int blocks)
 * 16 mask bytes per block to mix values: v > T counts as 256, then
 * (((v * opa) >> 8) + 4) >> 3. Reads up to one block past the end of mask.
 * k: 4, opa, 32, 256, T */
    FUNC    lz_s3_mask
    ee.vld.128.ip   q4, a4, 16
    ee.vld.128.ip   q5, a4, 16
    ee.vld.128.ip   q6, a4, 16
    ee.vld.128.ip   q7, a4, 16
    ssai    8
    ee.ld.128.usar.ip q3, a3, 16
    loopgtz a5, 1f
    ee.vld.128.ip   q1, a3, 16
    ee.vld.128.ip   q2, a4, 0           /* T */
    ee.src.q.qup    q0, q3, q1
    ee.zero.q       q1
    ee.vzip.8       q0, q1              /* bytes to 16 bit: first 8, last 8 */
    ee.vcmp.gt.s16  q2, q0, q2
    ee.andq         q2, q2, q7
    ee.vmax.s16     q0, q0, q2
    ee.vld.128.ip   q2, a4, 0
    ee.vmul.u16     q0, q0, q5
    ee.vcmp.gt.s16  q2, q1, q2
    ee.vadds.s16    q0, q0, q4
    ee.andq         q2, q2, q7
    ee.vmul.u16     q0, q0, q6
    ee.vmax.s16     q1, q1, q2
    ee.vst.128.ip   q0, a2, 16
    ee.vmul.u16     q1, q1, q5
    nop
    ee.vadds.s16    q1, q1, q4
    ee.vmul.u16     q1, q1, q6
    nop
    ee.vst.128.ip   q1, a2, 16
1:  retw
    .size   lz_s3_mask, . - lz_s3_mask

#endif
