/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_CORE_H
#define NTASI_APPLE_MCA_CORE_H

/*
 * Apple MCA (Multi-Channel Audio, I2S/TDM SERDES) register contract,
 * host-testable seam.
 *
 * Ported from the GPL-2.0 Linux driver sound/soc/apple/mca.c and the machine
 * policy in sound/soc/apple/macaudio.c at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  Only register numbers, field
 * positions and computed values are reproduced -- see LICENSES.md.
 *
 * T6020 geometry (arch/arm64/boot/dts/apple/t602x-die0.dtsi:923-945):
 *   cluster window 0x39b600000 + 0x10000  -> 4 clusters of 0x4000
 *   switch  window 0x39b500000 + 0x20000
 *   clocks  nco 0..3       power ps_audio_p + ps_mca0..3
 *   AIC     1211..1214
 *
 * Everything in this file is arithmetic on register offsets and field values.
 * There is no MMIO, no WDK dependency, and no ordering: the *ordering* of the
 * writes lives in AppleMcaAudio.c and is documented in
 * drivers/AppleMcaAudio/README.md sections 4 and 6.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- geometry, mca.c:120-122 and the probe arithmetic at mca.c:1160-1161 -- */

#define NTASI_MCA_CLUSTER_STRIDE 0x4000u
#define NTASI_MCA_SWITCH_STRIDE  0x8000u
#define NTASI_MCA_MAX_CLUSTERS   6u   /* mca.c MAX_NCLUSTERS; T6020 has 4 */

/* T6020 constants, for the driver's own sanity checks. */
#define NTASI_MCA_T6020_CLUSTER_COUNT   4u
#define NTASI_MCA_T6020_CLUSTER_WINDOW  0x10000u
#define NTASI_MCA_T6020_SWITCH_WINDOW   0x20000u

/*
 * mca.c:1160-1161:
 *   nclusters = (resource_size(res) - CLUSTER_STRIDE) / CLUSTER_STRIDE + 1;
 * with an explicit reject when the window is smaller than one stride.
 * Returns 0 for a window that cannot hold a cluster.
 */
uint32_t ntasi_mca_cluster_count(uint64_t cluster_window_size);

/* Byte offset of cluster `cl` within the cluster window. */
uint32_t ntasi_mca_cluster_offset(uint32_t cl);

/* -- per-cluster registers, mca.c:47-68 --------------------------------- */

#define NTASI_MCA_REG_STATUS             0x000u
#define NTASI_MCA_STATUS_MCLK_EN         (1u << 0)
#define NTASI_MCA_REG_MCLK_CONF          0x004u
#define NTASI_MCA_MCLK_CONF_DIV_MASK     0x00000F00u /* GENMASK(11, 8) */
#define NTASI_MCA_MCLK_CONF_DIV_SHIFT    8u

#define NTASI_MCA_REG_SYNCGEN_STATUS     0x100u
#define NTASI_MCA_SYNCGEN_STATUS_EN      (1u << 0)
#define NTASI_MCA_REG_SYNCGEN_MCLK_SEL   0x104u
#define NTASI_MCA_SYNCGEN_MCLK_SEL_MASK  0x0000000Fu /* GENMASK(3, 0) */
#define NTASI_MCA_REG_SYNCGEN_HI_PERIOD  0x108u
#define NTASI_MCA_REG_SYNCGEN_LO_PERIOD  0x10Cu

#define NTASI_MCA_REG_PORT_ENABLES       0x600u
#define NTASI_MCA_PORT_ENABLES_CLOCKS    0x00000006u /* GENMASK(2, 1) */
#define NTASI_MCA_PORT_ENABLES_TX_DATA   (1u << 3)
#define NTASI_MCA_REG_PORT_CLOCK_SEL     0x604u
#define NTASI_MCA_PORT_CLOCK_SEL_MASK    0x00000F00u /* GENMASK(11, 8) */
#define NTASI_MCA_PORT_CLOCK_SEL_SHIFT   8u
#define NTASI_MCA_REG_PORT_DATA_SEL      0x608u

#define NTASI_MCA_REG_INTSTATE           0x700u
#define NTASI_MCA_REG_INTMASK            0x704u

/* -- SERDES unit bases, relative to the cluster, mca.c:71-83 ------------ */

#define NTASI_MCA_CLUSTER_RXA_OFF 0x200u
#define NTASI_MCA_CLUSTER_TXA_OFF 0x300u
#define NTASI_MCA_CLUSTER_RXB_OFF 0x400u
#define NTASI_MCA_CLUSTER_TXB_OFF 0x500u

/*
 * Asahi compiles with USE_RXB_FOR_CAPTURE defined (mca.c:44), so playback uses
 * TXA and capture uses RXB.  Reproduce that choice: the DMA-adapter register
 * selection in the switch window depends on it.
 */
#define NTASI_MCA_CLUSTER_TX_OFF NTASI_MCA_CLUSTER_TXA_OFF
#define NTASI_MCA_CLUSTER_RX_OFF NTASI_MCA_CLUSTER_RXB_OFF

/*
 * -- per-SERDES-unit registers, mca.c:85-107 --
 *
 * NOTE the TX/RX asymmetry.  TX and RX are different units so the offsets do
 * not actually collide, but they are NOT the same layout and must not share a
 * struct:
 *      offset   TX                RX
 *      0x00     STATUS            STATUS
 *      0x04     CONF              PORT
 *      0x08     BITSTART          CONF
 *      0x0c     SLOTMASK (x4)     BITSTART
 *      0x10     -                 SLOTMASK (x2)
 */
#define NTASI_MCA_REG_SERDES_STATUS      0x00u
#define NTASI_MCA_SERDES_STATUS_EN       (1u << 0)
#define NTASI_MCA_SERDES_STATUS_RST      (1u << 1)

#define NTASI_MCA_REG_TX_SERDES_CONF     0x04u
#define NTASI_MCA_REG_TX_SERDES_BITSTART 0x08u
#define NTASI_MCA_REG_TX_SERDES_SLOTMASK 0x0Cu

#define NTASI_MCA_REG_RX_SERDES_PORT     0x04u
#define NTASI_MCA_REG_RX_SERDES_CONF     0x08u
#define NTASI_MCA_REG_RX_SERDES_BITSTART 0x0Cu
#define NTASI_MCA_REG_RX_SERDES_SLOTMASK 0x10u

/* SERDES_CONF fields */
#define NTASI_MCA_SERDES_CONF_NCHANS_MASK      0x0000000Fu /* GENMASK(3, 0) */
#define NTASI_MCA_SERDES_CONF_WIDTH_MASK       0x000001F0u /* GENMASK(8, 4) */
#define NTASI_MCA_SERDES_CONF_WIDTH_16BIT      0x040u
#define NTASI_MCA_SERDES_CONF_WIDTH_20BIT      0x080u
#define NTASI_MCA_SERDES_CONF_WIDTH_24BIT      0x0C0u
#define NTASI_MCA_SERDES_CONF_WIDTH_32BIT      0x100u
#define NTASI_MCA_SERDES_CONF_BCLK_POL         0x400u
#define NTASI_MCA_SERDES_CONF_LSB_FIRST        0x800u
#define NTASI_MCA_SERDES_CONF_UNK1             (1u << 12)
#define NTASI_MCA_SERDES_CONF_UNK2             (1u << 13)
#define NTASI_MCA_SERDES_CONF_UNK3             (1u << 14)
#define NTASI_MCA_SERDES_CONF_NO_DATA_FEEDBACK (1u << 15)
#define NTASI_MCA_SERDES_CONF_SYNC_SEL_MASK    0x00070000u /* GENMASK(18, 16) */
#define NTASI_MCA_SERDES_CONF_SYNC_SEL_SHIFT   16u

/* -- switch-window registers, mca.c:110-118 ----------------------------- */

#define NTASI_MCA_DMA_ADAPTER_TX_LSB_PAD_MASK 0x0000001Fu /* GENMASK(4, 0) */
#define NTASI_MCA_DMA_ADAPTER_TX_NCHANS_MASK  0x00000060u /* GENMASK(6, 5) */
#define NTASI_MCA_DMA_ADAPTER_RX_MSB_PAD_MASK 0x00001F00u /* GENMASK(12, 8) */
#define NTASI_MCA_DMA_ADAPTER_RX_NCHANS_MASK  0x00006000u /* GENMASK(14, 13) */
#define NTASI_MCA_DMA_ADAPTER_NCHANS_MASK     0x00700000u /* GENMASK(22, 20) */

uint32_t ntasi_mca_dma_adapter_a_offset(uint32_t cl);
uint32_t ntasi_mca_dma_adapter_b_offset(uint32_t cl);

/* -- clock-mux window (m1n1 src/clk.c) ---------------------------------- *
 *
 * m1n1's clk_set_mca_muxes() read-modify-writes CLK_MUX = GENMASK(27,24) in
 * every 4-byte word of the ADT /arm-io/mca-switch window, to
 * NCO_BASE + min(NUM_NCOS - 1, word_index).
 *
 * IMPORTANT: it is only ever called from kboot_boot(), i.e. the Linux boot
 * path.  On this project's m1n1 -> Mu -> Windows path it never runs, so the
 * muxes are in whatever state iBoot left them.  See
 * drivers/AppleMcaAudio/README.md section 3, including why the window's address is
 * NOT the Linux switch window and must be read from the ADT.
 */
#define NTASI_MCA_CLK_MUX_MASK   0x0F000000u
#define NTASI_MCA_CLK_MUX_SHIFT  24u
#define NTASI_MCA_CLK_NCO_BASE   5u
#define NTASI_MCA_CLK_NUM_NCOS   5u

/* Value m1n1 would write for word `index`, given the current register value. */
uint32_t ntasi_mca_clk_mux_write_value(uint32_t current, uint32_t index);

/* -- computed values --------------------------------------------------- */

enum ntasi_mca_status {
    NTASI_MCA_OK = 0,
    NTASI_MCA_ERR_ARGUMENT = -1,
    NTASI_MCA_ERR_WIDTH = -2,   /* slot width not 16/20/24/32 */
    NTASI_MCA_ERR_CLUSTER = -3, /* cluster index out of range */
    NTASI_MCA_ERR_RATIO = -4,   /* bclk ratio unusable */
};

/* SERDES_CONF WIDTH field for a slot width of 16/20/24/32 (mca.c:424-441). */
int ntasi_mca_serdes_width_bits(uint32_t slot_width, uint32_t *out);

/*
 * Build the (mask, value) pair mca_configure_serdes() applies to a unit's
 * CONF register (mca.c:411-451).  `slots` may be 0, in which case NCHANS is
 * programmed as 0 (mca.c uses max(slots,1) - 1).
 *
 * TX sets UNK1|UNK2|UNK3.  RX sets UNK1|UNK2|NO_DATA_FEEDBACK and clears UNK3.
 * These bits are unexplained upstream but mandatory; do not "clean them up".
 */
int ntasi_mca_serdes_conf(uint32_t cl, uint32_t slots, uint32_t slot_width, bool is_tx,
                          uint32_t *out_mask, uint32_t *out_value);

/*
 * Clear the highest set bits of `mask` until it has at most `nchans` bits set
 * (mca.c:415-421, mca_crop_mask).
 */
uint32_t ntasi_mca_crop_mask(uint32_t mask, uint32_t nchans);

/*
 * The four TX slot-mask words mca_configure_serdes() writes at
 * TX_SERDES_SLOTMASK + {0, 4, 8, 0xc} (mca.c:453-462).  Note words 1 and 3 are
 * *inverted* masks.
 */
void ntasi_mca_tx_slotmask_words(uint32_t mask, uint32_t nchans, uint32_t out[4]);

/*
 * The two RX slot-mask words at RX_SERDES_SLOTMASK + {0, 4} (mca.c:464-468).
 * The RX port mask goes separately to RX_SERDES_PORT.
 */
void ntasi_mca_rx_slotmask_words(uint32_t mask, uint32_t nchans, uint32_t out[2]);

/*
 * DMA adapter register value (mca.c:676-684).  `pad` is 32 - sample_width and
 * the channel count is ceiled to 4.  The TX_NCHANS/RX_NCHANS constants 0x2 are
 * literal in mca.c, which itself carries the comment
 * "TODO: Here the register semantics aren't clear."
 */
int ntasi_mca_dma_adapter_value(uint32_t channels, uint32_t sample_width, uint32_t *out);

/*
 * FSYNC duty cycle halves (mca.c:706-709):
 *   hi = (bclk_ratio / 2) - 1
 *   lo = ((bclk_ratio + 1) / 2) - 1
 * Rejects bclk_ratio < 2, which would underflow.
 */
int ntasi_mca_syncgen_periods(uint32_t bclk_ratio, uint32_t *out_hi, uint32_t *out_lo);

/* MCLK_CONF value mca.c:710 writes: FIELD_PREP(MCLK_CONF_DIV, 1). */
uint32_t ntasi_mca_mclk_conf_value(uint32_t div);

/* SYNCGEN_MCLK_SEL for a clock-provider frontend: cluster + 1 (mca.c:312). */
int ntasi_mca_syncgen_mclk_sel_provider(uint32_t cl, uint32_t *out);

/* SYNCGEN_MCLK_SEL for a clock-consumer frontend: port + 6 + 1 (mca.c:378). */
int ntasi_mca_syncgen_mclk_sel_consumer(uint32_t port, uint32_t *out);

/* PORT_DATA_SEL value selecting frontend cluster `fe` TXA (mca.c:66, 838). */
int ntasi_mca_port_data_sel_txa(uint32_t fe_cluster, uint32_t *out);

/* PORT_CLOCK_SEL value selecting frontend cluster `fe` (mca.c:861). */
int ntasi_mca_port_clock_sel(uint32_t fe_cluster, uint32_t *out);

/* NCO rate a cluster needs: bclk_ratio * sample_rate (mca.c:713). */
int ntasi_mca_nco_rate(uint32_t bclk_ratio, uint32_t sample_rate, uint64_t *out);

/*
 * The SYNC_SEL values the pre-trigger reset dance walks through
 * (mca_fe_early_trigger, mca.c:205-234), in order:
 *   0, 7, <assert RST>, <wait>, 0, cl + 1
 * Exposed as data so the driver's sequence and the tests agree on it.
 */
#define NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_A 0u
#define NTASI_MCA_EARLY_TRIGGER_SYNC_SEL_B 7u
/* mca.c comments say "wait 5 us for good measure" but calls udelay(50). */
#define NTASI_MCA_EARLY_TRIGGER_RST_DELAY_US 50u
/* "ADMAC gets started right after this ... needed for that to be reliable" */
#define NTASI_MCA_EARLY_TRIGGER_SETTLE_US 100u

/* -- J414s machine parameters (macaudio.c + t600x-j314-j316.dtsi) ------- */

/* MACAUDIO_SLOTWIDTH (macaudio.c:47) */
#define NTASI_MCA_J414S_SLOT_WIDTH 32u
/* Primary FE bclk_ratio (macaudio.c:209) -- the jack */
#define NTASI_MCA_J414S_BCLK_RATIO_PRIMARY 64u
/* Secondary FE bclk_ratio (macaudio.c:218) -- the speaker array */
#define NTASI_MCA_J414S_BCLK_RATIO_SECONDARY 256u
/* MACAUDIO_MAX_BCLK_FREQ (macaudio.c:56) */
#define NTASI_MCA_MAX_BCLK_FREQ 24576000u
/* Speakers occupy MCA clusters 0 and 1; the jack occupies cluster 2. */
#define NTASI_MCA_J414S_SPEAKER_CLUSTER_LEFT  0u
#define NTASI_MCA_J414S_SPEAKER_CLUSTER_RIGHT 1u
#define NTASI_MCA_J414S_JACK_CLUSTER          2u
/* Per-backend TDM masks, derived in drivers/AppleMcaAudio/README.md section 7. */
#define NTASI_MCA_J414S_TDM_MASK_LEFT  0x15u
#define NTASI_MCA_J414S_TDM_MASK_RIGHT 0x2Au

/*
 * Highest sample rate the amplifier chain can take at a given bclk ratio:
 * MACAUDIO_MAX_BCLK_FREQ / bclk_ratio (macaudio_fe_startup).  Returns 0 for a
 * zero ratio.
 */
uint32_t ntasi_mca_max_sample_rate(uint32_t bclk_ratio);

/*
 * Frontend TDM parameters macaudio_fe_init() derives from a bclk ratio
 * (macaudio.c:1006-1012): nslots = bclk_ratio / MACAUDIO_SLOTWIDTH and
 * tx_mask = rx_mask = (1 << nslots) - 1.
 */
int ntasi_mca_fe_tdm_params(uint32_t bclk_ratio, uint32_t *out_slots, uint32_t *out_mask);

#endif /* NTASI_APPLE_MCA_CORE_H */
