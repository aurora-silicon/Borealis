/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Apple MCA register/field arithmetic.  See AppleMcaCore.h for provenance.
 */

#include "AppleMcaCore.h"

uint32_t ntasi_mca_cluster_count(uint64_t cluster_window_size)
{
    if (cluster_window_size < NTASI_MCA_CLUSTER_STRIDE)
        return 0u; /* mca.c:1159-1160 rejects this with -EINVAL */

    return (uint32_t)((cluster_window_size - NTASI_MCA_CLUSTER_STRIDE) /
                          NTASI_MCA_CLUSTER_STRIDE +
                      1u);
}

uint32_t ntasi_mca_cluster_offset(uint32_t cl)
{
    return cl * NTASI_MCA_CLUSTER_STRIDE;
}

uint32_t ntasi_mca_dma_adapter_a_offset(uint32_t cl)
{
    return NTASI_MCA_SWITCH_STRIDE * cl;
}

uint32_t ntasi_mca_dma_adapter_b_offset(uint32_t cl)
{
    return NTASI_MCA_SWITCH_STRIDE * cl + 0x4000u;
}

uint32_t ntasi_mca_clk_mux_write_value(uint32_t current, uint32_t index)
{
    uint32_t nco = NTASI_MCA_CLK_NUM_NCOS - 1u;

    if (index < nco)
        nco = index;
    nco += NTASI_MCA_CLK_NCO_BASE;

    return (current & ~NTASI_MCA_CLK_MUX_MASK) |
           ((nco << NTASI_MCA_CLK_MUX_SHIFT) & NTASI_MCA_CLK_MUX_MASK);
}

int ntasi_mca_serdes_width_bits(uint32_t slot_width, uint32_t *out)
{
    if (out == NULL)
        return NTASI_MCA_ERR_ARGUMENT;

    switch (slot_width) {
    case 16u: *out = NTASI_MCA_SERDES_CONF_WIDTH_16BIT; break;
    case 20u: *out = NTASI_MCA_SERDES_CONF_WIDTH_20BIT; break;
    case 24u: *out = NTASI_MCA_SERDES_CONF_WIDTH_24BIT; break;
    case 32u: *out = NTASI_MCA_SERDES_CONF_WIDTH_32BIT; break;
    default: return NTASI_MCA_ERR_WIDTH;
    }

    return NTASI_MCA_OK;
}

int ntasi_mca_serdes_conf(uint32_t cl, uint32_t slots, uint32_t slot_width, bool is_tx,
                          uint32_t *out_mask, uint32_t *out_value)
{
    uint32_t width = 0;
    uint32_t mask;
    uint32_t value;
    uint32_t nchans_field;
    int rc;

    if (out_mask == NULL || out_value == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (cl >= NTASI_MCA_MAX_CLUSTERS)
        return NTASI_MCA_ERR_CLUSTER;

    rc = ntasi_mca_serdes_width_bits(slot_width, &width);
    if (rc != NTASI_MCA_OK)
        return rc;

    /* mca.c:413: FIELD_PREP(SERDES_CONF_NCHANS, max(slots, 1) - 1) */
    nchans_field = (slots > 1u ? slots : 1u) - 1u;
    if (nchans_field > (NTASI_MCA_SERDES_CONF_NCHANS_MASK))
        nchans_field = NTASI_MCA_SERDES_CONF_NCHANS_MASK;

    mask = NTASI_MCA_SERDES_CONF_WIDTH_MASK | NTASI_MCA_SERDES_CONF_NCHANS_MASK;
    value = (nchans_field & NTASI_MCA_SERDES_CONF_NCHANS_MASK) | width;

    /* mca.c:443-444: SYNC_SEL = cluster + 1 */
    mask |= NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK;
    value |= ((cl + 1u) << NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT) &
             NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK;

    if (is_tx) {
        /* mca.c:446-450 */
        mask |= NTASI_MCA_SERDES_CONF_UNK1 | NTASI_MCA_SERDES_CONF_UNK2 |
                NTASI_MCA_SERDES_CONF_UNK3;
        value |= NTASI_MCA_SERDES_CONF_UNK1 | NTASI_MCA_SERDES_CONF_UNK2 |
                 NTASI_MCA_SERDES_CONF_UNK3;
    } else {
        /* mca.c:450-456: UNK3 is in the mask but NOT in the value */
        mask |= NTASI_MCA_SERDES_CONF_UNK1 | NTASI_MCA_SERDES_CONF_UNK2 |
                NTASI_MCA_SERDES_CONF_UNK3 | NTASI_MCA_SERDES_CONF_NO_DATA_FEEDBACK;
        value |= NTASI_MCA_SERDES_CONF_UNK1 | NTASI_MCA_SERDES_CONF_UNK2 |
                 NTASI_MCA_SERDES_CONF_NO_DATA_FEEDBACK;
    }

    *out_mask = mask;
    *out_value = value;
    return NTASI_MCA_OK;
}

uint32_t ntasi_mca_crop_mask(uint32_t mask, uint32_t nchans)
{
    /* mca.c:415-421: while (hweight32(mask) > nchans) mask &= ~(1 << __fls(mask)) */
    for (;;) {
        uint32_t popcount = 0;
        uint32_t highest = 0;
        uint32_t i;
        bool any = false;

        for (i = 0; i < 32u; i++) {
            if ((mask & (1u << i)) != 0u) {
                popcount++;
                highest = i;
                any = true;
            }
        }

        if (!any || popcount <= nchans)
            return mask;

        mask &= ~(1u << highest);
    }
}

void ntasi_mca_tx_slotmask_words(uint32_t mask, uint32_t nchans, uint32_t out[4])
{
    out[0] = 0xffffffffu;
    out[1] = ~ntasi_mca_crop_mask(mask, nchans);
    out[2] = 0xffffffffu;
    out[3] = ~mask;
}

void ntasi_mca_rx_slotmask_words(uint32_t mask, uint32_t nchans, uint32_t out[2])
{
    out[0] = 0xffffffffu;
    out[1] = ~ntasi_mca_crop_mask(mask, nchans);
}

int ntasi_mca_dma_adapter_value(uint32_t channels, uint32_t sample_width, uint32_t *out)
{
    uint32_t pad;
    uint32_t nchans_ceiled;
    uint32_t value;

    if (out == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (sample_width == 0u || sample_width > 32u)
        return NTASI_MCA_ERR_WIDTH;

    /* mca.c:674 */
    pad = 32u - sample_width;

    /* mca.c:679: min_t(int, params_channels(params), 4) */
    nchans_ceiled = channels > 4u ? 4u : channels;

    value = ((nchans_ceiled << 20) & NTASI_MCA_DMA_ADAPTER_NCHANS_MASK) |
            ((0x2u << 5) & NTASI_MCA_DMA_ADAPTER_TX_NCHANS_MASK) |
            ((0x2u << 13) & NTASI_MCA_DMA_ADAPTER_RX_NCHANS_MASK) |
            ((pad << 0) & NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK) |
            ((pad << 8) & NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK);

    *out = value;
    return NTASI_MCA_OK;
}

int ntasi_mca_syncgen_periods(uint32_t bclk_ratio, uint32_t *out_hi, uint32_t *out_lo)
{
    if (out_hi == NULL || out_lo == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (bclk_ratio < 2u)
        return NTASI_MCA_ERR_RATIO;

    *out_hi = (bclk_ratio / 2u) - 1u;
    *out_lo = ((bclk_ratio + 1u) / 2u) - 1u;
    return NTASI_MCA_OK;
}

uint32_t ntasi_mca_mclk_conf_value(uint32_t div)
{
    return (div << NTASI_MCA_MCLK_CONF_DIV_SHIFT) & NTASI_MCA_MCLK_CONF_DIV_MASK;
}

int ntasi_mca_syncgen_mclk_sel_provider(uint32_t cl, uint32_t *out)
{
    if (out == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (cl >= NTASI_MCA_MAX_CLUSTERS)
        return NTASI_MCA_ERR_CLUSTER;

    *out = cl + 1u;
    return NTASI_MCA_OK;
}

int ntasi_mca_syncgen_mclk_sel_consumer(uint32_t port, uint32_t *out)
{
    if (out == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (port >= NTASI_MCA_MAX_CLUSTERS)
        return NTASI_MCA_ERR_CLUSTER;

    /* mca.c:378: port + 6 + 1 */
    *out = port + 7u;
    if (*out > NTASI_MCA_SYNCGEN_MCLK_SEL_MASK)
        return NTASI_MCA_ERR_CLUSTER;
    return NTASI_MCA_OK;
}

int ntasi_mca_port_data_sel_txa(uint32_t fe_cluster, uint32_t *out)
{
    if (out == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (fe_cluster >= NTASI_MCA_MAX_CLUSTERS)
        return NTASI_MCA_ERR_CLUSTER;

    /* mca.c:66: PORT_DATA_SEL_TXA(cl) == 1 << (cl * 2) */
    *out = 1u << (fe_cluster * 2u);
    return NTASI_MCA_OK;
}

int ntasi_mca_port_clock_sel(uint32_t fe_cluster, uint32_t *out)
{
    if (out == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (fe_cluster >= NTASI_MCA_MAX_CLUSTERS)
        return NTASI_MCA_ERR_CLUSTER;

    *out = ((fe_cluster + 1u) << NTASI_MCA_PORT_CLOCK_SEL_SHIFT) &
           NTASI_MCA_PORT_CLOCK_SEL_MASK;
    return NTASI_MCA_OK;
}

int ntasi_mca_nco_rate(uint32_t bclk_ratio, uint32_t sample_rate, uint64_t *out)
{
    uint64_t rate;

    if (out == NULL)
        return NTASI_MCA_ERR_ARGUMENT;
    if (bclk_ratio == 0u || sample_rate == 0u)
        return NTASI_MCA_ERR_RATIO;

    rate = (uint64_t)bclk_ratio * (uint64_t)sample_rate;
    if (rate > NTASI_MCA_MAX_BCLK_FREQ)
        return NTASI_MCA_ERR_RATIO;

    *out = rate;
    return NTASI_MCA_OK;
}

uint32_t ntasi_mca_max_sample_rate(uint32_t bclk_ratio)
{
    if (bclk_ratio == 0u)
        return 0u;
    return NTASI_MCA_MAX_BCLK_FREQ / bclk_ratio;
}

int ntasi_mca_fe_tdm_params(uint32_t bclk_ratio, uint32_t *out_slots, uint32_t *out_mask)
{
    uint32_t slots;

    if (out_slots == NULL || out_mask == NULL)
        return NTASI_MCA_ERR_ARGUMENT;

    slots = bclk_ratio / NTASI_MCA_J414S_SLOT_WIDTH;
    if (slots == 0u || slots > 32u)
        return NTASI_MCA_ERR_RATIO;

    *out_slots = slots;
    *out_mask = (slots == 32u) ? 0xffffffffu : ((1u << slots) - 1u);
    return NTASI_MCA_OK;
}
