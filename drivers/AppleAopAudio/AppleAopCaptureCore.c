/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AOP microphone capture ring + sample-format contract.  See
 * AppleAopCaptureCore.h for provenance and for the three silent-when-wrong
 * constants.
 */

#include <string.h>

#include "AppleAopCaptureCore.h"
#include "../AppleMcaAudio/AppleAdmacCore.h"

uint32_t ntasi_aop_capture_frame_bytes(uint32_t channels)
{
    return channels * (NTASI_AOP_MIC_SAMPLE_BITS / 8u);
}

uint32_t ntasi_aop_capture_out_frame_bytes(uint32_t channels,
                                           enum ntasi_aop_sample_format format)
{
    switch (format) {
    case NTASI_AOP_FMT_FLOAT32_LE:
    case NTASI_AOP_FMT_PCM32_LE:
        return channels * 4u;
    case NTASI_AOP_FMT_PCM16_LE:
        return channels * 2u;
    default:
        return 0;
    }
}

int ntasi_aop_capture_format_check(uint32_t rate, uint32_t channels, uint32_t bits,
                                   bool is_float)
{
    if (rate != NTASI_AOP_MIC_RATE)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (channels != NTASI_AOP_MIC_CHANNELS)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (bits != NTASI_AOP_MIC_SAMPLE_BITS)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (!is_float)
        return NTASI_AOP_ERR_UNSUPPORTED;
    return NTASI_AOP_OK;
}

/* -- ring planning ------------------------------------------------------- */

int ntasi_aop_capture_plan(uint32_t rate, uint32_t channels,
                           uint32_t requested_period_bytes, uint32_t requested_periods,
                           struct ntasi_aop_capture_plan *out)
{
    uint32_t frame_bytes;
    uint32_t period_bytes;
    uint32_t min_period;
    uint64_t ring;
    uint64_t mapped;

    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (rate != NTASI_AOP_MIC_RATE || channels != NTASI_AOP_MIC_CHANNELS)
        return NTASI_AOP_ERR_UNSUPPORTED;
    if (requested_periods < NTASI_AOP_MIC_PERIODS_MIN ||
        requested_periods > NTASI_AOP_CAPTURE_MAX_PERIODS)
        return NTASI_AOP_ERR_ARGUMENT;

    frame_bytes = ntasi_aop_capture_frame_bytes(channels);
    if (frame_bytes == 0)
        return NTASI_AOP_ERR_ARGUMENT;

    /*
     * The smallest legal period is the first whole frame count at or above the
     * hardware's 256-byte floor; for 3 x f32 that is 22 frames == 264 bytes.
     */
    min_period = ((NTASI_AOP_MIC_PERIOD_BYTES_MIN + frame_bytes - 1u) / frame_bytes) *
                 frame_bytes;

    if (requested_period_bytes < min_period)
        return NTASI_AOP_ERR_ARGUMENT;

    period_bytes = requested_period_bytes;
    if (period_bytes > NTASI_AOP_MIC_PERIOD_BYTES_MAX)
        period_bytes = NTASI_AOP_MIC_PERIOD_BYTES_MAX;
    /* Round DOWN to a whole frame; never hand the DMA a partial frame. */
    period_bytes = (period_bytes / frame_bytes) * frame_bytes;
    if (period_bytes < min_period)
        return NTASI_AOP_ERR_ARGUMENT;

    ring = (uint64_t)period_bytes * requested_periods;

    /*
     * The ceiling is applied to the *mapped* size, not the raw ring, because
     * the DART maps whole pages: a 262,145-byte ring costs 17 pages of pinned
     * memory and 17 pages of stream-10 IOVA whatever its byte count says.
     */
    mapped = (ring + NTASI_AOP_DART_PAGE_SIZE - 1u) & ~(uint64_t)(NTASI_AOP_DART_PAGE_SIZE - 1u);
    if (mapped > NTASI_AOP_CAPTURE_MAX_RING_BYTES)
        return NTASI_AOP_ERR_CAPACITY;

    memset(out, 0, sizeof(*out));
    out->rate = rate;
    out->channels = channels;
    out->frame_bytes = frame_bytes;
    out->period_bytes = period_bytes;
    out->period_frames = period_bytes / frame_bytes;
    out->periods = requested_periods;
    out->ring_bytes = (uint32_t)ring;
    out->mapped_bytes = (uint32_t)mapped;
    return NTASI_AOP_OK;
}

/* -- ADMAC channel programming ------------------------------------------ */

int ntasi_aop_capture_bus_width(uint32_t *out)
{
    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (ntasi_admac_bus_width_value(NTASI_AOP_ADMAC_BUS_WIDTH_WORD_BYTES,
                                    NTASI_AOP_ADMAC_BUS_WIDTH_FRAME_WORDS,
                                    out) != NTASI_ADMAC_OK)
        return NTASI_AOP_ERR_UNSUPPORTED;
    return NTASI_AOP_OK;
}

int ntasi_aop_capture_fifoctl(uint32_t *out)
{
    if (out == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (ntasi_admac_fifoctl_value(NTASI_AOP_ADMAC_BUS_WIDTH_WORD_BYTES, out) !=
        NTASI_ADMAC_OK)
        return NTASI_AOP_ERR_UNSUPPORTED;
    return NTASI_AOP_OK;
}

uint32_t ntasi_aop_capture_channel(void)
{
    return NTASI_AOP_MIC_ADMAC_CHANNEL;
}

uint32_t ntasi_aop_capture_irq_index(void)
{
    return NTASI_AOP_ADMAC_IRQ_INDEX;
}

bool ntasi_aop_capture_channel_is_rx(uint32_t channel)
{
    return ntasi_admac_chan_direction(channel) == NTASI_ADMAC_DEV_TO_MEM;
}

int ntasi_aop_capture_next_descriptor(const struct ntasi_aop_capture_plan *plan,
                                      uint64_t ring_dva, uint64_t submitted,
                                      uint64_t *out_addr, uint32_t *out_length,
                                      uint64_t *out_next_submitted)
{
    uint64_t next = 0;
    int rc;

    if (plan == NULL || out_addr == NULL || out_length == NULL ||
        out_next_submitted == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (plan->ring_bytes == 0 || plan->period_bytes == 0)
        return NTASI_AOP_ERR_ARGUMENT;
    /* The DART maps whole pages; an unaligned ring base would silently alias. */
    if ((ring_dva % NTASI_AOP_DART_PAGE_SIZE) != 0)
        return NTASI_AOP_ERR_ARGUMENT;

    rc = ntasi_admac_cyclic_next_desc(ring_dva, plan->ring_bytes, plan->period_bytes,
                                      submitted, out_addr, &next);
    if (rc != NTASI_ADMAC_OK)
        return NTASI_AOP_ERR_MALFORMED;

    *out_length = plan->period_bytes;
    *out_next_submitted = next;
    return NTASI_AOP_OK;
}

int ntasi_aop_capture_position(const struct ntasi_aop_capture_plan *plan,
                               uint64_t submitted, uint32_t residue,
                               uint32_t *out_position)
{
    uint64_t delivered;

    if (plan == NULL || out_position == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if (plan->ring_bytes == 0)
        return NTASI_AOP_ERR_ARGUMENT;
    if (residue > plan->ring_bytes)
        return NTASI_AOP_ERR_MALFORMED;

    /* `submitted` runs modulo 2 * ring_bytes; fold it before subtracting. */
    delivered = submitted % plan->ring_bytes;
    if (delivered < residue)
        delivered += plan->ring_bytes;
    delivered -= residue;

    *out_position = (uint32_t)(delivered % plan->ring_bytes);
    return NTASI_AOP_OK;
}

/* -- sample conversion (integer only) ------------------------------------ */

int64_t ntasi_aop_f32_bits_to_scaled(uint32_t bits, unsigned int frac_bits)
{
    uint32_t exponent = (bits >> 23) & 0xffu;
    uint32_t mantissa = bits & 0x7fffffu;
    bool negative = (bits & 0x80000000u) != 0;
    int64_t max_value;
    int64_t min_value;
    uint64_t magnitude;
    uint64_t significand;
    int shift;

    if (frac_bits == 0 || frac_bits > 62u)
        return 0;

    max_value = ((int64_t)1 << frac_bits) - 1;
    min_value = -((int64_t)1 << frac_bits);

    if (exponent == 0xffu) {
        /* NaN has a non-zero mantissa; infinities saturate. */
        if (mantissa != 0)
            return 0;
        return negative ? min_value : max_value;
    }
    if (exponent == 0) {
        /*
         * Subnormals are below 2^-126, which is far under one LSB at any
         * frac_bits we use.  Zero is the correct rounded result and avoids a
         * separate code path.
         */
        return 0;
    }

    significand = (uint64_t)((1u << 23) | mantissa); /* 24 significant bits */
    /* value * 2^frac_bits == significand * 2^(exponent - 127 - 23 + frac_bits) */
    shift = (int)exponent - 127 - 23 + (int)frac_bits;

    if (shift >= 0) {
        /* Anything past this cannot fit; saturate without shifting out of range. */
        if (shift > 40)
            return negative ? min_value : max_value;
        magnitude = significand << shift;
    } else if (shift <= -64) {
        magnitude = 0;
    } else {
        unsigned int right = (unsigned int)(-shift);

        if (right > 63u) {
            magnitude = 0;
        } else {
            uint64_t half = (uint64_t)1 << (right - 1u);

            /* Round half away from zero, matching the usual audio convention. */
            magnitude = (significand + half) >> right;
        }
    }

    if (negative) {
        if (magnitude >= (uint64_t)(-(min_value + 1)) + 1u)
            return min_value;
        return -(int64_t)magnitude;
    }
    if (magnitude > (uint64_t)max_value)
        return max_value;
    return (int64_t)magnitude;
}

int32_t ntasi_aop_f32_bits_to_s32(uint32_t bits)
{
    int64_t scaled = ntasi_aop_f32_bits_to_scaled(bits, 31u);

    if (scaled > (int64_t)INT32_MAX)
        return INT32_MAX;
    if (scaled < (int64_t)INT32_MIN)
        return INT32_MIN;
    return (int32_t)scaled;
}

int16_t ntasi_aop_f32_bits_to_s16(uint32_t bits)
{
    int64_t scaled = ntasi_aop_f32_bits_to_scaled(bits, 15u);

    if (scaled > (int64_t)INT16_MAX)
        return INT16_MAX;
    if (scaled < (int64_t)INT16_MIN)
        return INT16_MIN;
    return (int16_t)scaled;
}

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void store_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void store_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

int ntasi_aop_capture_convert(const uint8_t *src, size_t src_bytes,
                              enum ntasi_aop_sample_format format, uint8_t *dst,
                              size_t dst_capacity, size_t *out_bytes)
{
    size_t samples;
    size_t i;
    size_t needed;

    if (src == NULL || dst == NULL || out_bytes == NULL)
        return NTASI_AOP_ERR_ARGUMENT;
    if ((src_bytes % 4u) != 0)
        return NTASI_AOP_ERR_ARGUMENT;

    samples = src_bytes / 4u;

    switch (format) {
    case NTASI_AOP_FMT_FLOAT32_LE:
    case NTASI_AOP_FMT_PCM32_LE:
        needed = samples * 4u;
        break;
    case NTASI_AOP_FMT_PCM16_LE:
        needed = samples * 2u;
        break;
    default:
        return NTASI_AOP_ERR_UNSUPPORTED;
    }

    if (dst_capacity < needed)
        return NTASI_AOP_ERR_CAPACITY;

    switch (format) {
    case NTASI_AOP_FMT_FLOAT32_LE:
        memcpy(dst, src, src_bytes);
        break;
    case NTASI_AOP_FMT_PCM32_LE:
        for (i = 0; i < samples; i++)
            store_le32(dst + i * 4u,
                       (uint32_t)ntasi_aop_f32_bits_to_s32(load_le32(src + i * 4u)));
        break;
    case NTASI_AOP_FMT_PCM16_LE:
        for (i = 0; i < samples; i++)
            store_le16(dst + i * 2u,
                       (uint16_t)ntasi_aop_f32_bits_to_s16(load_le32(src + i * 4u)));
        break;
    default:
        return NTASI_AOP_ERR_UNSUPPORTED;
    }

    *out_bytes = needed;
    return NTASI_AOP_OK;
}
