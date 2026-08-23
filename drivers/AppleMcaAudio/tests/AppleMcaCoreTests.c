/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Host tests for AppleMcaCore: MCA register offsets and computed field values. */

#include <stdio.h>
#include <string.h>

#include "../AppleMcaCore.h"

static int failures;

#define check(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static void test_cluster_geometry(void)
{
    /* T6020: 0x10000 window / 0x4000 stride -> 4 clusters (mca.c:1160-1161). */
    check(ntasi_mca_cluster_count(NTASI_MCA_T6020_CLUSTER_WINDOW) ==
          NTASI_MCA_T6020_CLUSTER_COUNT);
    /* T8103 for comparison: 0x18000 -> 6 clusters. */
    check(ntasi_mca_cluster_count(0x18000) == 6);
    /* A window smaller than one stride is rejected, matching mca.c's -EINVAL. */
    check(ntasi_mca_cluster_count(0x3fff) == 0);
    check(ntasi_mca_cluster_count(0) == 0);
    check(ntasi_mca_cluster_count(0x4000) == 1);

    check(ntasi_mca_cluster_offset(0) == 0x0000);
    check(ntasi_mca_cluster_offset(1) == 0x4000);
    check(ntasi_mca_cluster_offset(2) == 0x8000);
    check(ntasi_mca_cluster_offset(3) == 0xc000);
    /* Cluster 3 must be the last one that fits in the T6020 window. */
    check(ntasi_mca_cluster_offset(3) + NTASI_MCA_CLUSTER_STRIDE ==
          NTASI_MCA_T6020_CLUSTER_WINDOW);
}

static void test_switch_offsets(void)
{
    check(ntasi_mca_dma_adapter_a_offset(0) == 0x00000);
    check(ntasi_mca_dma_adapter_b_offset(0) == 0x04000);
    check(ntasi_mca_dma_adapter_a_offset(1) == 0x08000);
    check(ntasi_mca_dma_adapter_b_offset(1) == 0x0c000);
    check(ntasi_mca_dma_adapter_a_offset(2) == 0x10000);
    check(ntasi_mca_dma_adapter_b_offset(2) == 0x14000);
    check(ntasi_mca_dma_adapter_a_offset(3) == 0x18000);
    check(ntasi_mca_dma_adapter_b_offset(3) == 0x1c000);
    /* 4 clusters x 0x8000 exactly fills the declared switch window: an
     * independent confirmation that T6020 has 4 clusters. */
    check(ntasi_mca_dma_adapter_b_offset(3) + 0x4000 == NTASI_MCA_T6020_SWITCH_WINDOW);
}

static void test_serdes_offsets_are_not_symmetric(void)
{
    /* The TX/RX asymmetry at +0x04/+0x08/+0x0c is a real trap; pin it. */
    check(NTASI_MCA_REG_TX_SERDES_CONF == 0x04);
    check(NTASI_MCA_REG_RX_SERDES_CONF == 0x08);
    check(NTASI_MCA_REG_TX_SERDES_BITSTART == 0x08);
    check(NTASI_MCA_REG_RX_SERDES_BITSTART == 0x0c);
    check(NTASI_MCA_REG_TX_SERDES_SLOTMASK == 0x0c);
    check(NTASI_MCA_REG_RX_SERDES_SLOTMASK == 0x10);
    check(NTASI_MCA_REG_RX_SERDES_PORT == 0x04);

    /* Asahi builds with USE_RXB_FOR_CAPTURE. */
    check(NTASI_MCA_CLUSTER_TX_OFF == NTASI_MCA_CLUSTER_TXA_OFF);
    check(NTASI_MCA_CLUSTER_RX_OFF == NTASI_MCA_CLUSTER_RXB_OFF);
    check(NTASI_MCA_CLUSTER_RX_OFF == 0x400);
}

static void test_serdes_width(void)
{
    uint32_t v;

    check(ntasi_mca_serdes_width_bits(16, &v) == NTASI_MCA_OK && v == 0x040);
    check(ntasi_mca_serdes_width_bits(20, &v) == NTASI_MCA_OK && v == 0x080);
    check(ntasi_mca_serdes_width_bits(24, &v) == NTASI_MCA_OK && v == 0x0c0);
    check(ntasi_mca_serdes_width_bits(32, &v) == NTASI_MCA_OK && v == 0x100);
    check(ntasi_mca_serdes_width_bits(8, &v) == NTASI_MCA_ERR_WIDTH);
    check(ntasi_mca_serdes_width_bits(32, NULL) == NTASI_MCA_ERR_ARGUMENT);

    /* Every width value must fit the declared field. */
    check((0x040u & NTASI_MCA_SERDES_CONF_WIDTH_MASK) == 0x040u);
    check((0x100u & NTASI_MCA_SERDES_CONF_WIDTH_MASK) == 0x100u);
}

static void test_serdes_conf(void)
{
    uint32_t mask, value;

    /* TX on cluster 0, 8 slots of 32 bits: the speaker-array frontend. */
    check(ntasi_mca_serdes_conf(0, 8, 32, true, &mask, &value) == NTASI_MCA_OK);
    check((value & NTASI_MCA_SERDES_CONF_NCHANS_MASK) == 7u); /* max(8,1)-1 */
    check((value & NTASI_MCA_SERDES_CONF_WIDTH_MASK) == 0x100u);
    check(((value & NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK) >>
           NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT) == 1u); /* cluster + 1 */
    /* TX sets all three UNK bits. */
    check((value & NTASI_MCA_SERDES_CONF_UNK1) != 0);
    check((value & NTASI_MCA_SERDES_CONF_UNK2) != 0);
    check((value & NTASI_MCA_SERDES_CONF_UNK3) != 0);
    check((value & NTASI_MCA_SERDES_CONF_NO_DATA_FEEDBACK) == 0);
    /* Everything the value sets must be inside the mask. */
    check((value & ~mask) == 0);

    /* RX on cluster 2: UNK3 is masked but cleared, NO_DATA_FEEDBACK is set. */
    check(ntasi_mca_serdes_conf(2, 2, 32, false, &mask, &value) == NTASI_MCA_OK);
    check((value & NTASI_MCA_SERDES_CONF_UNK1) != 0);
    check((value & NTASI_MCA_SERDES_CONF_UNK2) != 0);
    check((value & NTASI_MCA_SERDES_CONF_UNK3) == 0);
    check((mask & NTASI_MCA_SERDES_CONF_UNK3) != 0);
    check((value & NTASI_MCA_SERDES_CONF_NO_DATA_FEEDBACK) != 0);
    check(((value & NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK) >>
           NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT) == 3u);
    check((value & ~mask) == 0);

    /* slots == 0 behaves as max(slots,1)-1 == 0, like mca.c. */
    check(ntasi_mca_serdes_conf(0, 0, 32, true, &mask, &value) == NTASI_MCA_OK);
    check((value & NTASI_MCA_SERDES_CONF_NCHANS_MASK) == 0u);
    check(ntasi_mca_serdes_conf(1, 1, 32, true, &mask, &value) == NTASI_MCA_OK);
    check((value & NTASI_MCA_SERDES_CONF_NCHANS_MASK) == 0u);

    check(ntasi_mca_serdes_conf(NTASI_MCA_MAX_CLUSTERS, 2, 32, true, &mask, &value) ==
          NTASI_MCA_ERR_CLUSTER);
    check(ntasi_mca_serdes_conf(0, 2, 33, true, &mask, &value) == NTASI_MCA_ERR_WIDTH);
    check(ntasi_mca_serdes_conf(0, 2, 32, true, NULL, &value) == NTASI_MCA_ERR_ARGUMENT);
}

static void test_crop_mask(void)
{
    /* mca_crop_mask clears the *highest* set bits until popcount <= nchans. */
    check(ntasi_mca_crop_mask(0x3f, 6) == 0x3f);
    check(ntasi_mca_crop_mask(0x3f, 3) == 0x07);
    check(ntasi_mca_crop_mask(0x3f, 1) == 0x01);
    check(ntasi_mca_crop_mask(0x3f, 0) == 0x00);
    check(ntasi_mca_crop_mask(0x15, 2) == 0x05);
    check(ntasi_mca_crop_mask(0x2a, 2) == 0x0a);
    check(ntasi_mca_crop_mask(0x00, 4) == 0x00);
    check(ntasi_mca_crop_mask(0x80000001u, 1) == 0x00000001u);
    /* nchans above the popcount is a no-op. */
    check(ntasi_mca_crop_mask(0x15, 99) == 0x15);
}

static void test_slotmask_words(void)
{
    uint32_t tx[4];
    uint32_t rx[2];

    /* Speaker frontend: mask 0xff over 8 slots, 6 real channels. */
    ntasi_mca_tx_slotmask_words(0xff, 6, tx);
    check(tx[0] == 0xffffffffu);
    check(tx[1] == ~0x3fu);      /* cropped to 6 bits */
    check(tx[2] == 0xffffffffu);
    check(tx[3] == ~0xffu);      /* full mask, inverted */

    /* Words 1 and 3 are inverted; that inversion is the trap. */
    ntasi_mca_tx_slotmask_words(0x15, 3, tx);
    check(tx[1] == ~0x15u);
    check(tx[3] == ~0x15u);

    ntasi_mca_rx_slotmask_words(0xffff, 2, rx);
    check(rx[0] == 0xffffffffu);
    check(rx[1] == ~0x3u);
}

static void test_dma_adapter_value(void)
{
    uint32_t v;

    /* 32-bit samples -> pad 0; 6 channels -> ceiled to 4. */
    check(ntasi_mca_dma_adapter_value(6, 32, &v) == NTASI_MCA_OK);
    check(((v & NTASI_MCA_DMA_ADAPTER_NCHANS_MASK) >> 20) == 4u);
    check(((v & NTASI_MCA_DMA_ADAPTER_TX_NCHANS_MASK) >> 5) == 2u);
    check(((v & NTASI_MCA_DMA_ADAPTER_RX_NCHANS_MASK) >> 13) == 2u);
    check((v & NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK) == 0u);
    check(((v & NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK) >> 8) == 0u);

    /* 16-bit samples -> pad 16 in both pad fields. */
    check(ntasi_mca_dma_adapter_value(2, 16, &v) == NTASI_MCA_OK);
    check((v & NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK) == 16u);
    check(((v & NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK) >> 8) == 16u);
    check(((v & NTASI_MCA_DMA_ADAPTER_NCHANS_MASK) >> 20) == 2u);

    /* 24-bit -> pad 8. */
    check(ntasi_mca_dma_adapter_value(2, 24, &v) == NTASI_MCA_OK);
    check((v & NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK) == 8u);

    /* No bits may land outside the five declared fields. */
    check(ntasi_mca_dma_adapter_value(4, 16, &v) == NTASI_MCA_OK);
    check((v & ~(NTASI_MCA_DMA_ADAPTER_NCHANS_MASK | NTASI_MCA_DMA_ADAPTER_TX_NCHANS_MASK |
                 NTASI_MCA_DMA_ADAPTER_RX_NCHANS_MASK |
                 NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK |
                 NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK)) == 0);

    check(ntasi_mca_dma_adapter_value(2, 0, &v) == NTASI_MCA_ERR_WIDTH);
    check(ntasi_mca_dma_adapter_value(2, 33, &v) == NTASI_MCA_ERR_WIDTH);
    check(ntasi_mca_dma_adapter_value(2, 32, NULL) == NTASI_MCA_ERR_ARGUMENT);
}

static void test_syncgen_periods(void)
{
    uint32_t hi, lo;

    /* Speaker array: bclk_ratio 256 -> 127/127. */
    check(ntasi_mca_syncgen_periods(256, &hi, &lo) == NTASI_MCA_OK);
    check(hi == 127 && lo == 127);

    /* Jack: bclk_ratio 64 -> 31/31. */
    check(ntasi_mca_syncgen_periods(64, &hi, &lo) == NTASI_MCA_OK);
    check(hi == 31 && lo == 31);

    /* Odd ratio splits unevenly by one, as the formula demands. */
    check(ntasi_mca_syncgen_periods(65, &hi, &lo) == NTASI_MCA_OK);
    check(hi == 31 && lo == 32);
    check(hi + lo + 2 == 65);

    /* Ratios below 2 would underflow; refuse them. */
    check(ntasi_mca_syncgen_periods(1, &hi, &lo) == NTASI_MCA_ERR_RATIO);
    check(ntasi_mca_syncgen_periods(0, &hi, &lo) == NTASI_MCA_ERR_RATIO);
    check(ntasi_mca_syncgen_periods(2, &hi, &lo) == NTASI_MCA_OK && hi == 0 && lo == 0);
}

static void test_mclk_and_selects(void)
{
    uint32_t v;

    /* mca.c writes FIELD_PREP(MCLK_CONF_DIV, 1). */
    check(ntasi_mca_mclk_conf_value(1) == 0x100u);
    check((ntasi_mca_mclk_conf_value(1) & ~NTASI_MCA_MCLK_CONF_DIV_MASK) == 0);
    check(ntasi_mca_mclk_conf_value(0xf) == 0xf00u);
    /* Overflowing the 4-bit field truncates rather than corrupting neighbours. */
    check((ntasi_mca_mclk_conf_value(0x1f) & ~NTASI_MCA_MCLK_CONF_DIV_MASK) == 0);

    check(ntasi_mca_syncgen_mclk_sel_provider(0, &v) == NTASI_MCA_OK && v == 1);
    check(ntasi_mca_syncgen_mclk_sel_provider(3, &v) == NTASI_MCA_OK && v == 4);
    check(ntasi_mca_syncgen_mclk_sel_provider(6, &v) == NTASI_MCA_ERR_CLUSTER);

    /* Consumer frontends select port + 6 + 1. */
    check(ntasi_mca_syncgen_mclk_sel_consumer(0, &v) == NTASI_MCA_OK && v == 7);
    check(ntasi_mca_syncgen_mclk_sel_consumer(2, &v) == NTASI_MCA_OK && v == 9);
    /* The field is 4 bits, so port 9+ cannot be encoded. */
    check(ntasi_mca_syncgen_mclk_sel_consumer(9, &v) == NTASI_MCA_ERR_CLUSTER);

    check(ntasi_mca_port_data_sel_txa(0, &v) == NTASI_MCA_OK && v == 0x1);
    check(ntasi_mca_port_data_sel_txa(1, &v) == NTASI_MCA_OK && v == 0x4);
    check(ntasi_mca_port_data_sel_txa(2, &v) == NTASI_MCA_OK && v == 0x10);
    check(ntasi_mca_port_data_sel_txa(3, &v) == NTASI_MCA_OK && v == 0x40);

    check(ntasi_mca_port_clock_sel(0, &v) == NTASI_MCA_OK && v == 0x100);
    check(ntasi_mca_port_clock_sel(1, &v) == NTASI_MCA_OK && v == 0x200);
    check((ntasi_mca_port_clock_sel(3, &v), (v & ~NTASI_MCA_PORT_CLOCK_SEL_MASK)) == 0);
}

static void test_nco_rate_and_limits(void)
{
    uint64_t rate;

    /* Speaker array at 48 kHz: 256 * 48000 = 12.288 MHz. */
    check(ntasi_mca_nco_rate(256, 48000, &rate) == NTASI_MCA_OK);
    check(rate == 12288000u);

    /* Jack at 48 kHz: 64 * 48000 = 3.072 MHz. */
    check(ntasi_mca_nco_rate(64, 48000, &rate) == NTASI_MCA_OK);
    check(rate == 3072000u);

    /* The chain's ceiling is MACAUDIO_MAX_BCLK_FREQ; above it must be refused
     * rather than programmed. */
    check(ntasi_mca_nco_rate(256, 96000, &rate) == NTASI_MCA_OK);
    check(rate == 24576000u && rate == NTASI_MCA_MAX_BCLK_FREQ);
    check(ntasi_mca_nco_rate(256, 192000, &rate) == NTASI_MCA_ERR_RATIO);
    check(ntasi_mca_nco_rate(0, 48000, &rate) == NTASI_MCA_ERR_RATIO);

    /* Derived rate ceilings per frontend. */
    check(ntasi_mca_max_sample_rate(256) == 96000);
    check(ntasi_mca_max_sample_rate(64) == 384000);
    check(ntasi_mca_max_sample_rate(0) == 0);
}

static void test_fe_tdm_params(void)
{
    uint32_t slots, mask;

    /* macaudio_fe_init: nslots = bclk_ratio / 32, mask = (1 << nslots) - 1. */
    check(ntasi_mca_fe_tdm_params(NTASI_MCA_J414S_BCLK_RATIO_SECONDARY, &slots, &mask) ==
          NTASI_MCA_OK);
    check(slots == 8 && mask == 0xff);

    check(ntasi_mca_fe_tdm_params(NTASI_MCA_J414S_BCLK_RATIO_PRIMARY, &slots, &mask) ==
          NTASI_MCA_OK);
    check(slots == 2 && mask == 0x3);

    /* Ratios that do not reach one slot are refused. */
    check(ntasi_mca_fe_tdm_params(16, &slots, &mask) == NTASI_MCA_ERR_RATIO);
    check(ntasi_mca_fe_tdm_params(0, &slots, &mask) == NTASI_MCA_ERR_RATIO);

    /* 32 slots must not shift by 32 (undefined behaviour). */
    check(ntasi_mca_fe_tdm_params(1024, &slots, &mask) == NTASI_MCA_OK);
    check(slots == 32 && mask == 0xffffffffu);
    check(ntasi_mca_fe_tdm_params(1056, &slots, &mask) == NTASI_MCA_ERR_RATIO);
}

static void test_j414s_topology_constants(void)
{
    /* The per-backend TDM masks together cover slots 0..5 with no overlap. */
    check((NTASI_MCA_J414S_TDM_MASK_LEFT & NTASI_MCA_J414S_TDM_MASK_RIGHT) == 0);
    check((NTASI_MCA_J414S_TDM_MASK_LEFT | NTASI_MCA_J414S_TDM_MASK_RIGHT) == 0x3f);
    /* Speakers on clusters 0 and 1, jack on cluster 2 -- all within T6020's 4. */
    check(NTASI_MCA_J414S_SPEAKER_CLUSTER_LEFT < NTASI_MCA_T6020_CLUSTER_COUNT);
    check(NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT < NTASI_MCA_T6020_CLUSTER_COUNT);
    check(NTASI_MCA_J414S_JACK_CLUSTER < NTASI_MCA_T6020_CLUSTER_COUNT);
    check(NTASI_MCA_J414S_SLOT_WIDTH == 32);
}

static void test_clk_mux_values(void)
{
    /* m1n1 clk_set_mca_muxes(): NCO_BASE + min(NUM_NCOS - 1, index). */
    check(((ntasi_mca_clk_mux_write_value(0, 0) & NTASI_MCA_CLK_MUX_MASK) >>
           NTASI_MCA_CLK_MUX_SHIFT) == 5);
    check(((ntasi_mca_clk_mux_write_value(0, 1) & NTASI_MCA_CLK_MUX_MASK) >>
           NTASI_MCA_CLK_MUX_SHIFT) == 6);
    check(((ntasi_mca_clk_mux_write_value(0, 4) & NTASI_MCA_CLK_MUX_MASK) >>
           NTASI_MCA_CLK_MUX_SHIFT) == 9);
    /* Clamped at NUM_NCOS - 1. */
    check(((ntasi_mca_clk_mux_write_value(0, 5) & NTASI_MCA_CLK_MUX_MASK) >>
           NTASI_MCA_CLK_MUX_SHIFT) == 9);
    check(((ntasi_mca_clk_mux_write_value(0, 8192) & NTASI_MCA_CLK_MUX_MASK) >>
           NTASI_MCA_CLK_MUX_SHIFT) == 9);

    /* It is a read-modify-write: bits outside CLK_MUX are preserved. */
    check(ntasi_mca_clk_mux_write_value(0xdeadbeefu, 0) ==
          ((0xdeadbeefu & ~NTASI_MCA_CLK_MUX_MASK) | (5u << 24)));
}

int main(void)
{
    test_cluster_geometry();
    test_switch_offsets();
    test_serdes_offsets_are_not_symmetric();
    test_serdes_width();
    test_serdes_conf();
    test_crop_mask();
    test_slotmask_words();
    test_dma_adapter_value();
    test_syncgen_periods();
    test_mclk_and_selects();
    test_nco_rate_and_limits();
    test_fe_tdm_params();
    test_j414s_topology_constants();
    test_clk_mux_values();

    if (failures != 0) {
        printf("apple-mca: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("apple-mca: MCA register contract passed\n");
    return 0;
}
