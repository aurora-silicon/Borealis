/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * The two J414s capture streams and the register plans that configure them.
 * See AppleMcaCaptureCore.h for provenance, for why the topology is Apple's
 * rather than Asahi's, and for the RX-only invariant.
 */

#include "AppleMcaCaptureCore.h"

/*
 * VERIFIED, from the pinned live ADT capture.
 *
 * SENSE: cluster 0 receives twelve 16-bit channels (mask 0xfff).  The link runs
 * at the speaker frontend's bclk_ratio of 256, so with 16-bit slots the frame
 * holds sixteen slots and the first twelve carry the six amplifiers' I and V.
 * ASSUMED, and flagged as such: that the twelve channels occupy slots 0..11 of
 * a sixteen-slot 16-bit frame rather than some other packing.  The ADT gives
 * the mask (0xfff), the count (12) and the width (16); it does not state the
 * slot width, and 256/16 == 16 is the only arrangement in which a mask of 0xfff
 * selects twelve whole channels of the stated width inside the stated frame.
 * ntasi_mca_capture_check_sense_slots() cross-checks the result against the
 * per-amplifier imon/vmon slots and against speakersafetyd's channel numbering,
 * which is a genuinely independent constraint on the same arrangement.
 *
 * MIC: cluster 2 receives one 32-bit channel (mask 0x1).  The jack frontend's
 * bclk_ratio is 64 and MACAUDIO_SLOTWIDTH is 32, so the frame is two 32-bit
 * slots and the microphone is the first of them.
 */
const struct ntasi_mca_capture_desc
    ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_STREAM_COUNT] = {
    {
        /* .name */ "sense",
        /* .cluster */ 0u,
        /* .unit_b */ false,
        /* .admac_channel */ 1u,
        /* .channels */ 12u,
        /* .slot_mask */ 0xFFFu,
        /* .sample_bits */ 16u,
        /* .slot_width */ 16u,
        /* .bclk_ratio */ NTASI_MCA_J414S_BCLK_RATIO_SECONDARY,
        /* .default_rate */ 48000u,
        /* .internal_bclk_loopback */ true,
    },
    {
        /* .name */ "headset-mic",
        /* .cluster */ NTASI_MCA_J414S_JACK_CLUSTER,
        /* .unit_b */ true,
        /* .admac_channel */ 11u,
        /* .channels */ 1u,
        /* .slot_mask */ 0x1u,
        /* .sample_bits */ 32u,
        /* .slot_width */ NTASI_MCA_J414S_SLOT_WIDTH,
        /* .bclk_ratio */ NTASI_MCA_J414S_BCLK_RATIO_PRIMARY,
        /* .default_rate */ 48000u,
        /* .internal_bclk_loopback */ true,
    },
};

/* ------------------------------------------------------------- helpers -- */

static int capture_emit(struct ntasi_mca_capture_write *out, size_t capacity,
                        size_t *count, uint32_t offset, uint32_t mask,
                        uint32_t value)
{
    if (out == NULL || count == NULL) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    if (*count >= capacity) {
        return NTASI_MCA_CAPTURE_ERR_CAPACITY;
    }
    out[*count].offset = offset;
    out[*count].mask = mask;
    out[*count].value = value & mask;
    (*count)++;
    return NTASI_MCA_CAPTURE_OK;
}

#define EMIT(offset, mask, value)                                                \
    do {                                                                         \
        int rc_ = capture_emit(out, capacity, &n, (uint32_t)(offset),            \
                               (uint32_t)(mask), (uint32_t)(value));             \
        if (rc_ != NTASI_MCA_CAPTURE_OK) {                                       \
            return rc_;                                                          \
        }                                                                        \
    } while (0)

uint32_t ntasi_mca_capture_serdes_offset(const struct ntasi_mca_capture_desc *d)
{
    if (d == NULL) {
        return 0u;
    }
    return d->unit_b ? NTASI_MCA_CLUSTER_RXB_OFF : NTASI_MCA_CLUSTER_RXA_OFF;
}

uint32_t ntasi_mca_capture_slots(const struct ntasi_mca_capture_desc *d)
{
    if (d == NULL || d->slot_width == 0u) {
        return 0u;
    }
    return d->bclk_ratio / d->slot_width;
}

uint32_t ntasi_mca_capture_frame_bytes(const struct ntasi_mca_capture_desc *d)
{
    if (d == NULL) {
        return 0u;
    }
    return d->channels * (d->sample_bits / 8u);
}

int ntasi_mca_capture_validate(const struct ntasi_mca_capture_desc *d)
{
    uint32_t derived;
    uint32_t slots;
    uint32_t popcount = 0;
    uint32_t mask;

    if (d == NULL) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }

    /* The channel number is not taken on trust: re-derive it. */
    derived = ntasi_admac_mca_channel(d->cluster, d->unit_b, true);
    if (derived != d->admac_channel) {
        return NTASI_MCA_CAPTURE_ERR_DIRECTION;
    }
    if (ntasi_admac_chan_direction(d->admac_channel) != NTASI_ADMAC_DEV_TO_MEM) {
        return NTASI_MCA_CAPTURE_ERR_DIRECTION;
    }
    if (d->admac_channel >= NTASI_ADMAC_T6020_CHANNELS) {
        return NTASI_MCA_CAPTURE_ERR_DIRECTION;
    }
    if (d->cluster >= NTASI_MCA_T6020_CLUSTER_COUNT) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }

    if (d->sample_bits != 16u && d->sample_bits != 20u && d->sample_bits != 24u &&
        d->sample_bits != 32u) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }
    if (d->slot_width != 16u && d->slot_width != 20u && d->slot_width != 24u &&
        d->slot_width != 32u) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }
    if (d->sample_bits > d->slot_width) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }

    slots = ntasi_mca_capture_slots(d);
    if (slots == 0u || slots * d->slot_width != d->bclk_ratio) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }
    /* SERDES_CONF.NCHANS is four bits, so a frame cannot exceed sixteen slots. */
    if (slots > 16u) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }

    for (mask = d->slot_mask; mask != 0u; mask &= mask - 1u) {
        popcount++;
    }
    if (popcount != d->channels) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }
    if (d->channels > slots) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }
    /* Every selected slot must exist in the frame. */
    if (slots < 32u && (d->slot_mask >> slots) != 0u) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }

    return NTASI_MCA_CAPTURE_OK;
}

/* ------------------------------------------------------------- plans ---- */

int ntasi_mca_capture_build_serdes_plan(const struct ntasi_mca_capture_desc *d,
                                        struct ntasi_mca_capture_write *out,
                                        size_t capacity, size_t *out_count)
{
    uint32_t unit;
    uint32_t conf_mask = 0;
    uint32_t conf_value = 0;
    uint32_t slotmask[2];
    size_t n = 0;
    int rc;

    if (d == NULL || out == NULL || out_count == NULL) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    rc = ntasi_mca_capture_validate(d);
    if (rc != NTASI_MCA_CAPTURE_OK) {
        return rc;
    }

    unit = ntasi_mca_capture_serdes_offset(d);

    if (ntasi_mca_serdes_conf(d->cluster, ntasi_mca_capture_slots(d), d->slot_width,
                              false, &conf_mask, &conf_value) != NTASI_MCA_OK) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }
    EMIT(unit + NTASI_MCA_REG_RX_SERDES_CONF, conf_mask, conf_value);

    /*
     * BITSTART = 1 is the I2S value.  The machine's DAI format is
     * I2S | CBC_CFC | GATED | IB_IF, and mca_fe_set_fmt() writes the same
     * bitstart to the TX and RX units; SERDES_CONF_BCLK_POL stays clear for
     * IB_IF, which the CONF write above already leaves alone.
     */
    EMIT(unit + NTASI_MCA_REG_RX_SERDES_BITSTART, 0xFFFFFFFFu, 1u);

    ntasi_mca_rx_slotmask_words(d->slot_mask, d->channels, slotmask);
    EMIT(unit + NTASI_MCA_REG_RX_SERDES_SLOTMASK + 0x0u, 0xFFFFFFFFu, slotmask[0]);
    EMIT(unit + NTASI_MCA_REG_RX_SERDES_SLOTMASK + 0x4u, 0xFFFFFFFFu, slotmask[1]);

    /* The receive unit listens to the port belonging to its own cluster; the
     * frontend and backend are the same cluster on this machine. */
    EMIT(unit + NTASI_MCA_REG_RX_SERDES_PORT, 0xFFFFFFFFu, 1u << d->cluster);

    *out_count = n;
    return NTASI_MCA_CAPTURE_OK;
}

int ntasi_mca_capture_dma_adapter(const struct ntasi_mca_capture_desc *d,
                                  uint32_t *out_offset, uint32_t *out_value)
{
    uint32_t value = 0;
    int rc;

    if (d == NULL || out_offset == NULL || out_value == NULL) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    rc = ntasi_mca_capture_validate(d);
    if (rc != NTASI_MCA_CAPTURE_OK) {
        return rc;
    }

    if (ntasi_mca_dma_adapter_value(d->channels, d->sample_bits, &value) !=
        NTASI_MCA_OK) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }

    *out_offset = d->unit_b ? ntasi_mca_dma_adapter_b_offset(d->cluster)
                            : ntasi_mca_dma_adapter_a_offset(d->cluster);
    *out_value = value;
    return NTASI_MCA_CAPTURE_OK;
}

int ntasi_mca_capture_build_admac_plan(const struct ntasi_mca_capture_desc *d,
                                       uint32_t irq_index, uint32_t carveout,
                                       struct ntasi_mca_capture_write *out,
                                       size_t capacity, size_t *out_count)
{
    uint32_t word_bytes;
    uint32_t frame_words;
    uint32_t bus_width = 0;
    uint32_t fifoctl = 0;
    uint32_t ch;
    size_t n = 0;
    int rc;

    if (d == NULL || out == NULL || out_count == NULL) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    if (irq_index >= NTASI_ADMAC_IRQ_NOUTPUTS) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    rc = ntasi_mca_capture_validate(d);
    if (rc != NTASI_MCA_CAPTURE_OK) {
        return rc;
    }

    ch = d->admac_channel;
    word_bytes = d->sample_bits / 8u;
    frame_words = (d->channels < 4u) ? d->channels : 4u;
    /* BUS_WIDTH only encodes frame sizes of 1, 2 or 4 words. */
    if (frame_words == 3u) {
        frame_words = 2u;
    }

    if (ntasi_admac_bus_width_value(word_bytes, frame_words, &bus_width) !=
        NTASI_ADMAC_OK) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }
    if (ntasi_admac_fifoctl_value(word_bytes, &fifoctl) != NTASI_ADMAC_OK) {
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }

    EMIT(ntasi_admac_reg_chan_ctl(ch), 0xFFFFFFFFu, 0u);
    EMIT(ntasi_admac_reg_bus_width(ch), 0xFFFFFFFFu, bus_width);
    EMIT(ntasi_admac_reg_chan_fifoctl(ch), 0xFFFFFFFFu, fifoctl);
    EMIT(ntasi_admac_reg_chan_sram_carveout(ch), 0xFFFFFFFFu, carveout);
    EMIT(ntasi_admac_reg_chan_intstatus(ch, irq_index), 0xFFFFFFFFu,
         NTASI_ADMAC_STATUS_DESC_DONE | NTASI_ADMAC_STATUS_ERR);
    /* No interrupt by design; see the header. */
    EMIT(ntasi_admac_reg_chan_intmask(ch, irq_index), 0xFFFFFFFFu, 0u);

    *out_count = n;
    return NTASI_MCA_CAPTURE_OK;
}

int ntasi_mca_capture_build_trigger_plan(const struct ntasi_mca_capture_desc *d,
                                         struct ntasi_mca_capture_write *out,
                                         size_t capacity, size_t *out_count,
                                         size_t *out_rst_delay_after,
                                         size_t *out_settle_delay_after)
{
    uint32_t unit;
    uint32_t conf;
    size_t n = 0;
    int rc;

    if (d == NULL || out == NULL || out_count == NULL ||
        out_rst_delay_after == NULL || out_settle_delay_after == NULL) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    rc = ntasi_mca_capture_validate(d);
    if (rc != NTASI_MCA_CAPTURE_OK) {
        return rc;
    }

    unit = ntasi_mca_capture_serdes_offset(d);
    conf = unit + NTASI_MCA_REG_RX_SERDES_CONF;

    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_A << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_B << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    EMIT(unit + NTASI_MCA_REG_SERDES_STATUS,
         NTASI_MCA_SERDES_STATUS_EN | NTASI_MCA_SERDES_STATUS_RST,
         NTASI_MCA_SERDES_STATUS_RST);
    /* delay NTASI_MCA_EARLY_TRIGGER_RST_DELAY_US here, then confirm RST clear */
    *out_rst_delay_after = n;
    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_A << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    EMIT(conf, NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK,
         (d->cluster + 1u) << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT);
    /* delay NTASI_MCA_EARLY_TRIGGER_SETTLE_US here, then start ADMAC */
    *out_settle_delay_after = n;

    *out_count = n;
    return NTASI_MCA_CAPTURE_OK;
}

void ntasi_mca_capture_serdes_enable(const struct ntasi_mca_capture_desc *d,
                                     struct ntasi_mca_capture_write *out)
{
    if (d == NULL || out == NULL) {
        return;
    }
    out->offset = ntasi_mca_capture_serdes_offset(d) + NTASI_MCA_REG_SERDES_STATUS;
    out->mask = NTASI_MCA_SERDES_STATUS_EN | NTASI_MCA_SERDES_STATUS_RST;
    out->value = NTASI_MCA_SERDES_STATUS_EN;
}

void ntasi_mca_capture_serdes_disable(const struct ntasi_mca_capture_desc *d,
                                      struct ntasi_mca_capture_write *out)
{
    if (d == NULL || out == NULL) {
        return;
    }
    out->offset = ntasi_mca_capture_serdes_offset(d) + NTASI_MCA_REG_SERDES_STATUS;
    out->mask = NTASI_MCA_SERDES_STATUS_EN;
    out->value = 0u;
}

/* --------------------------------------------------------- sense slots -- */

int ntasi_mca_capture_check_sense_slots(const uint8_t *imon_slots,
                                        const uint8_t *vmon_slots, size_t count,
                                        uint32_t sense_channels)
{
    uint32_t seen = 0;
    size_t i;

    if (imon_slots == NULL || vmon_slots == NULL || count == 0u) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    if (sense_channels == 0u || sense_channels > 32u) {
        return NTASI_MCA_CAPTURE_ERR_ARGUMENT;
    }
    if (count * 2u != sense_channels) {
        /* Every amplifier contributes exactly one current and one voltage
         * channel; anything else means the sense stream and the amplifier
         * inventory describe different hardware. */
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }

    for (i = 0; i < count; i++) {
        uint32_t is_chan;
        uint32_t vs_chan;

        /* speakersafetyd's is_chan/vs_chan are the DT slot divided by two, and
         * that identity is itself a cross-check: an odd slot would mean the two
         * descriptions disagree about the packing. */
        if ((imon_slots[i] % 2u) != 0u || (vmon_slots[i] % 2u) != 0u) {
            return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
        }
        is_chan = (uint32_t)imon_slots[i] / 2u;
        vs_chan = (uint32_t)vmon_slots[i] / 2u;

        if (is_chan >= sense_channels || vs_chan >= sense_channels) {
            return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
        }
        if ((seen & (1u << is_chan)) != 0u || (seen & (1u << vs_chan)) != 0u) {
            return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
        }
        seen |= (1u << is_chan) | (1u << vs_chan);
    }

    if (sense_channels == 32u) {
        if (seen != 0xFFFFFFFFu) {
            return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
        }
    } else if (seen != ((1u << sense_channels) - 1u)) {
        /* A gap means some channel of the sense stream is never modelled. */
        return NTASI_MCA_CAPTURE_ERR_GEOMETRY;
    }

    return NTASI_MCA_CAPTURE_OK;
}
