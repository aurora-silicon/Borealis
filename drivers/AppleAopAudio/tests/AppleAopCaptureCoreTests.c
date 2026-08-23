/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Host tests for AppleAopCaptureCore: the mic ring plan and sample converters. */

#include <stdio.h>
#include <string.h>

#include "../AppleAopCaptureCore.h"
#include "../../AppleMcaAudio/AppleAdmacCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

/*
 * Float literals are used only to *build test vectors*; the code under test
 * never touches the FPU.  The tests convert through a union so the exact bit
 * pattern is what is fed in.
 */
static uint32_t f32_bits(float v)
{
    union {
        float f;
        uint32_t u;
    } cvt;

    cvt.f = v;
    return cvt.u;
}

static void test_format_check(void)
{
    check(ntasi_aop_capture_format_check(48000, 3, 32, true) == NTASI_AOP_OK);
    check(ntasi_aop_capture_format_check(44100, 3, 32, true) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_capture_format_check(96000, 3, 32, true) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_capture_format_check(48000, 2, 32, true) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_capture_format_check(48000, 4, 32, true) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_capture_format_check(48000, 3, 16, true) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_capture_format_check(48000, 3, 32, false) == NTASI_AOP_ERR_UNSUPPORTED);

    check(ntasi_aop_capture_frame_bytes(3) == 12);
    check(ntasi_aop_capture_out_frame_bytes(3, NTASI_AOP_FMT_FLOAT32_LE) == 12);
    check(ntasi_aop_capture_out_frame_bytes(3, NTASI_AOP_FMT_PCM32_LE) == 12);
    check(ntasi_aop_capture_out_frame_bytes(3, NTASI_AOP_FMT_PCM16_LE) == 6);
}

static void test_plan(void)
{
    struct ntasi_aop_capture_plan plan;

    /* A 10 ms period: 480 frames * 12 bytes == 5760, over the 0x4000 ceiling?  No. */
    check(ntasi_aop_capture_plan(48000, 3, 5760, 4, &plan) == NTASI_AOP_OK);
    check(plan.period_bytes == 5760);
    check(plan.period_frames == 480);
    check(plan.periods == 4);
    check(plan.ring_bytes == 5760 * 4);
    /*
     * 23040 bytes over a 16384-byte dart-aop page is 2 pages, not 3.  The
     * original expectation here was computed against an 8 KiB page; the live
     * ADT says `page-size = 16384` for dart-aop, so the implementation is
     * right and this line was wrong.
     */
    check(plan.mapped_bytes == 2u * NTASI_AOP_DART_PAGE_SIZE);
    check(plan.mapped_bytes == 32768u);
    check(plan.frame_bytes == 12);

    /* A request that is not a whole frame is rounded down, never up. */
    check(ntasi_aop_capture_plan(48000, 3, 5765, 2, &plan) == NTASI_AOP_OK);
    check(plan.period_bytes == 5760);

    /* The hardware ceiling clamps, and the clamp still lands on a frame. */
    check(ntasi_aop_capture_plan(48000, 3, 0x8000, 2, &plan) == NTASI_AOP_OK);
    check(plan.period_bytes <= NTASI_AOP_MIC_PERIOD_BYTES_MAX);
    check((plan.period_bytes % 12u) == 0);
    check(plan.period_bytes == 16380); /* floor(0x4000 / 12) * 12 */

    /* The smallest legal period is the first whole frame at or above 256. */
    check(ntasi_aop_capture_plan(48000, 3, 264, 2, &plan) == NTASI_AOP_OK);
    check(plan.period_bytes == 264);
    check(ntasi_aop_capture_plan(48000, 3, 263, 2, &plan) == NTASI_AOP_ERR_ARGUMENT);
    check(ntasi_aop_capture_plan(48000, 3, 0, 2, &plan) == NTASI_AOP_ERR_ARGUMENT);

    /* Fewer than two periods is not a cyclic ring. */
    check(ntasi_aop_capture_plan(48000, 3, 5760, 1, &plan) == NTASI_AOP_ERR_ARGUMENT);
    check(ntasi_aop_capture_plan(48000, 3, 5760, 0, &plan) == NTASI_AOP_ERR_ARGUMENT);
    check(ntasi_aop_capture_plan(48000, 3, 5760, NTASI_AOP_CAPTURE_MAX_PERIODS + 1u,
                                 &plan) == NTASI_AOP_ERR_ARGUMENT);

    /*
     * The ring ceiling, which is a real bound rather than a decorative one:
     * the largest request the hardware clamps admit (period 16380 x 64
     * periods == 1,048,320 bytes == 64 DART pages) is refused.
     */
    check(ntasi_aop_capture_plan(48000, 3, 16380, 64, &plan) == NTASI_AOP_ERR_CAPACITY);
    /* Exactly at the ceiling is allowed; one page over is not. */
    check(ntasi_aop_capture_plan(48000, 3, 16380, 16, &plan) == NTASI_AOP_OK);
    check(plan.ring_bytes == 16380u * 16u);
    check(plan.mapped_bytes == NTASI_AOP_CAPTURE_MAX_RING_BYTES);
    check(ntasi_aop_capture_plan(48000, 3, 16380, 17, &plan) == NTASI_AOP_ERR_CAPACITY);

    /* Format constraints apply to the plan too. */
    check(ntasi_aop_capture_plan(44100, 3, 5760, 2, &plan) == NTASI_AOP_ERR_UNSUPPORTED);
    check(ntasi_aop_capture_plan(48000, 2, 5760, 2, &plan) == NTASI_AOP_ERR_UNSUPPORTED);
}

static void test_admac_binding(void)
{
    uint32_t value = 0;

    /* Channel 1, odd, therefore capture; IRQ output index 2, not 1. */
    check(ntasi_aop_capture_channel() == 1);
    check(ntasi_aop_capture_irq_index() == 2);
    check(ntasi_aop_capture_channel_is_rx(1));
    check(!ntasi_aop_capture_channel_is_rx(0));

    /* The AOP instance's per-channel interrupt registers use index 2. */
    check(ntasi_admac_reg_chan_intmask(1, ntasi_aop_capture_irq_index()) !=
          ntasi_admac_reg_chan_intmask(1, 1));

    /* BUS_WIDTH == 32-bit words, 4-word frames == 0x22. */
    check(ntasi_aop_capture_bus_width(&value) == NTASI_AOP_OK);
    check(value == (NTASI_ADMAC_BUS_WIDTH_32BIT | NTASI_ADMAC_BUS_WIDTH_FRAME_4_WORDS));
    check(value == 0x22u);

    /* FIFOCTL: LIMIT = 0x30 * 4, THRESHOLD = 0x18 * 4. */
    check(ntasi_aop_capture_fifoctl(&value) == NTASI_AOP_OK);
    check((value & NTASI_ADMAC_FIFOCTL_THRESHOLD_MASK) == 0x18u * 4u);
    check(((value & NTASI_ADMAC_FIFOCTL_LIMIT_MASK) >> NTASI_ADMAC_FIFOCTL_LIMIT_SHIFT) ==
          0x30u * 4u);
}

static void test_cyclic_descriptors(void)
{
    struct ntasi_aop_capture_plan plan;
    uint64_t dva = 0x8000000000ull;
    uint64_t submitted = 0;
    uint64_t addr = 0;
    uint32_t length = 0;
    unsigned int i;

    check(ntasi_aop_capture_plan(48000, 3, 5760, 4, &plan) == NTASI_AOP_OK);

    for (i = 0; i < 4u; i++) {
        check(ntasi_aop_capture_next_descriptor(&plan, dva, submitted, &addr, &length,
                                                &submitted) == NTASI_AOP_OK);
        check(length == plan.period_bytes);
        check(addr == dva + (uint64_t)i * plan.period_bytes);
    }
    /* The fifth descriptor wraps to the start of the ring. */
    check(ntasi_aop_capture_next_descriptor(&plan, dva, submitted, &addr, &length,
                                            &submitted) == NTASI_AOP_OK);
    check(addr == dva);

    /* An unaligned ring base would silently alias inside the DART page. */
    check(ntasi_aop_capture_next_descriptor(&plan, dva + 4u, 0, &addr, &length,
                                            &submitted) == NTASI_AOP_ERR_ARGUMENT);
}

static void test_position(void)
{
    struct ntasi_aop_capture_plan plan;
    uint32_t position = 0;

    check(ntasi_aop_capture_plan(48000, 3, 5760, 4, &plan) == NTASI_AOP_OK);

    /* Nothing submitted, nothing outstanding. */
    check(ntasi_aop_capture_position(&plan, 0, 0, &position) == NTASI_AOP_OK);
    check(position == 0);

    /* Two periods submitted, one still outstanding. */
    check(ntasi_aop_capture_position(&plan, 2u * plan.period_bytes, plan.period_bytes,
                                     &position) == NTASI_AOP_OK);
    check(position == plan.period_bytes);

    /* The doubled modulus that apple-admac uses folds back correctly. */
    check(ntasi_aop_capture_position(&plan, plan.ring_bytes, 0, &position) == NTASI_AOP_OK);
    check(position == 0);
    check(ntasi_aop_capture_position(&plan, plan.ring_bytes + plan.period_bytes, 0,
                                     &position) == NTASI_AOP_OK);
    check(position == plan.period_bytes);

    /* A residue that exceeds the whole ring is a hardware read gone wrong. */
    check(ntasi_aop_capture_position(&plan, 0, plan.ring_bytes + 1u, &position) ==
          NTASI_AOP_ERR_MALFORMED);
}

static void test_f32_scaling(void)
{
    /* Exact powers of two are exact. */
    check(ntasi_aop_f32_bits_to_s32(f32_bits(0.0f)) == 0);
    check(ntasi_aop_f32_bits_to_s32(f32_bits(-0.0f)) == 0);
    check(ntasi_aop_f32_bits_to_s32(f32_bits(0.5f)) == 0x40000000);
    check(ntasi_aop_f32_bits_to_s32(f32_bits(-0.5f)) == -0x40000000);
    check(ntasi_aop_f32_bits_to_s32(f32_bits(0.25f)) == 0x20000000);

    /* Full scale saturates symmetrically at the container's limits. */
    check(ntasi_aop_f32_bits_to_s32(f32_bits(1.0f)) == INT32_MAX);
    check(ntasi_aop_f32_bits_to_s32(f32_bits(-1.0f)) == INT32_MIN);
    check(ntasi_aop_f32_bits_to_s32(f32_bits(2.5f)) == INT32_MAX);
    check(ntasi_aop_f32_bits_to_s32(f32_bits(-9.0f)) == INT32_MIN);

    check(ntasi_aop_f32_bits_to_s16(f32_bits(0.5f)) == 0x4000);
    check(ntasi_aop_f32_bits_to_s16(f32_bits(-0.5f)) == -0x4000);
    check(ntasi_aop_f32_bits_to_s16(f32_bits(1.0f)) == INT16_MAX);
    check(ntasi_aop_f32_bits_to_s16(f32_bits(-1.0f)) == INT16_MIN);
    check(ntasi_aop_f32_bits_to_s16(f32_bits(0.0f)) == 0);
    /* One LSB at 16 bits. */
    check(ntasi_aop_f32_bits_to_s16(f32_bits(1.0f / 32768.0f)) == 1);
    check(ntasi_aop_f32_bits_to_s16(f32_bits(-1.0f / 32768.0f)) == -1);
    /* Round half away from zero. */
    check(ntasi_aop_f32_bits_to_s16(f32_bits(0.5f / 32768.0f)) == 1);
    check(ntasi_aop_f32_bits_to_s16(f32_bits(-0.5f / 32768.0f)) == -1);
    /* Well below one LSB rounds to silence, not to a click. */
    check(ntasi_aop_f32_bits_to_s16(f32_bits(1.0f / 1048576.0f)) == 0);

    /* NaN is silence; infinities saturate. */
    check(ntasi_aop_f32_bits_to_s32(0x7fc00000u) == 0);
    check(ntasi_aop_f32_bits_to_s32(0xffc00000u) == 0);
    check(ntasi_aop_f32_bits_to_s32(0x7f800000u) == INT32_MAX);
    check(ntasi_aop_f32_bits_to_s32(0xff800000u) == INT32_MIN);

    /* Subnormals are far below one LSB at either width. */
    check(ntasi_aop_f32_bits_to_s32(0x00000001u) == 0);
    check(ntasi_aop_f32_bits_to_s32(0x807fffffu) == 0);

    /* Degenerate frac_bits are refused rather than shifting out of range. */
    check(ntasi_aop_f32_bits_to_scaled(f32_bits(0.5f), 0) == 0);
    check(ntasi_aop_f32_bits_to_scaled(f32_bits(0.5f), 63) == 0);
}

static void test_convert(void)
{
    uint8_t src[12];
    uint8_t dst[12];
    size_t written = 0;
    uint32_t bits;
    size_t i;

    /* Three interleaved samples: +0.5, -0.5, 0.0. */
    bits = f32_bits(0.5f);
    for (i = 0; i < 4; i++)
        src[i] = (uint8_t)((bits >> (8u * i)) & 0xffu);
    bits = f32_bits(-0.5f);
    for (i = 0; i < 4; i++)
        src[4 + i] = (uint8_t)((bits >> (8u * i)) & 0xffu);
    bits = f32_bits(0.0f);
    for (i = 0; i < 4; i++)
        src[8 + i] = (uint8_t)((bits >> (8u * i)) & 0xffu);

    check(ntasi_aop_capture_convert(src, sizeof(src), NTASI_AOP_FMT_FLOAT32_LE, dst,
                                    sizeof(dst), &written) == NTASI_AOP_OK);
    check(written == 12);
    check(memcmp(dst, src, 12) == 0);

    check(ntasi_aop_capture_convert(src, sizeof(src), NTASI_AOP_FMT_PCM32_LE, dst,
                                    sizeof(dst), &written) == NTASI_AOP_OK);
    check(written == 12);
    check(dst[0] == 0x00 && dst[1] == 0x00 && dst[2] == 0x00 && dst[3] == 0x40);
    check(dst[4] == 0x00 && dst[5] == 0x00 && dst[6] == 0x00 && dst[7] == 0xc0);
    check(dst[8] == 0 && dst[9] == 0 && dst[10] == 0 && dst[11] == 0);

    check(ntasi_aop_capture_convert(src, sizeof(src), NTASI_AOP_FMT_PCM16_LE, dst,
                                    sizeof(dst), &written) == NTASI_AOP_OK);
    check(written == 6);
    check(dst[0] == 0x00 && dst[1] == 0x40);
    check(dst[2] == 0x00 && dst[3] == 0xc0);
    check(dst[4] == 0x00 && dst[5] == 0x00);

    /* A short destination is refused, not truncated. */
    check(ntasi_aop_capture_convert(src, sizeof(src), NTASI_AOP_FMT_PCM32_LE, dst, 8,
                                    &written) == NTASI_AOP_ERR_CAPACITY);
    /* A source that is not a whole number of samples. */
    check(ntasi_aop_capture_convert(src, 10, NTASI_AOP_FMT_PCM32_LE, dst, sizeof(dst),
                                    &written) == NTASI_AOP_ERR_ARGUMENT);
    check(ntasi_aop_capture_convert(NULL, 0, NTASI_AOP_FMT_PCM32_LE, dst, sizeof(dst),
                                    &written) == NTASI_AOP_ERR_ARGUMENT);
}

int main(void)
{
    test_format_check();
    test_plan();
    test_admac_binding();
    test_cyclic_descriptors();
    test_position();
    test_f32_scaling();
    test_convert();

    if (failures != 0) {
        printf("apple-aop-capture-core: %d failure(s)\n", failures);
        return 1;
    }
    printf("apple-aop-capture-core: ok\n");
    return 0;
}
