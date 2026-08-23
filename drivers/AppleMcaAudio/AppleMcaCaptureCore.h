/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_CAPTURE_CORE_H
#define NTASI_APPLE_MCA_CAPTURE_CORE_H

/*
 * The two capture streams this machine actually has, and the exact register
 * writes that configure them.
 *
 * Clean reimplementation of the receive half of the GPL-2.0 Linux driver
 * sound/soc/apple/mca.c at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd; the register arithmetic itself is
 * in AppleMcaCore.h and is used from here rather than duplicated.  See
 * LICENSES.md.
 *
 * ==========================================================================
 *          THE TOPOLOGY IS APPLE'S, NOT ASAHI'S -- AND IT MATTERS
 * ==========================================================================
 * VERIFIED from the pinned live ADT capture (sha256 93d96b4a...), machine
 * checked by tools/verify-j414s-av-adt.py --section audio:
 *
 *   /arm-io/mca0/mca0a/audio-speaker      "audio-data,sn012776"
 *       TX mask 0x3f  (6 channels)   RX mask 0xfff (12 channels)
 *       RX sample width 16 bits;  mca0a carries `internal-bclk-loopback`
 *       dma-channels: TX id 40 -> ADMAC 0,  RX id 41 -> ADMAC 1
 *
 *   /arm-io/mca2/mca2b/audio-codec-input  "audio-data,cs42l84-input"
 *       TX mask 0x0   (0 channels)   RX mask 0x1  (1 channel)
 *       RX sample width 32 bits;  mca2b carries `internal-bclk-loopback`
 *       dma-channels: RX id 51 -> ADMAC 11
 *
 * Two consequences that contradict what a reading of Asahi's device tree would
 * suggest, and that this file is built around:
 *
 * 1. ALL SIX AMPLIFIERS AND ALL TWELVE I/V SENSE CHANNELS ARE ON CLUSTER 0.
 *    Twelve is six amplifiers' worth of I and V, and it is the same twelve that
 *    speakersafetyd's `channels = 12` reads.  Asahi splits the amps across
 *    clusters 0 and 1; that is the J314 wiring, not what this machine's own
 *    ADT describes.
 *
 * 2. THE SENSE CAPTURE IS ON UNIT A, NOT UNIT B.  ADMAC channel index is
 *    4*cluster + 2*(unit B) + (is RX), so ADMAC 1 is cluster 0 / unit A / RX,
 *    i.e. the RXA SERDES at cluster offset 0x200.  Asahi compiles mca.c with
 *    USE_RXB_FOR_CAPTURE and would use RXB; the ADT says otherwise for cluster
 *    0.  The headset microphone genuinely is on unit B (ADMAC 11 -> RXB at
 *    0x400), so this driver needs both, and hard-coding either one would break
 *    the other.  AppleMcaCore.h's NTASI_MCA_CLUSTER_RX_OFF is Asahi's choice
 *    and is deliberately NOT used here.
 *
 * ==========================================================================
 *                            RX ONLY, ALWAYS
 * ==========================================================================
 * Nothing in this file can produce a transmit configuration.  Every stream
 * descriptor is asserted at build time and again at run time to name an odd
 * (DEV_TO_MEM) ADMAC channel and an RX SERDES unit.  Enabling cluster 0's TX
 * SERDES or starting its even ADMAC channel would drive six amplifiers that
 * have no protection until the sense stream this very file captures has armed
 * the thermal supervisor.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAdmacCore.h"
#include "AppleMcaCore.h"

enum ntasi_mca_capture_status {
    NTASI_MCA_CAPTURE_OK = 0,
    NTASI_MCA_CAPTURE_ERR_ARGUMENT = -1,
    NTASI_MCA_CAPTURE_ERR_CAPACITY = -2,
    NTASI_MCA_CAPTURE_ERR_GEOMETRY = -3,
    NTASI_MCA_CAPTURE_ERR_DIRECTION = -4,
    NTASI_MCA_CAPTURE_ERR_RATE = -5,
};

enum ntasi_mca_capture_stream {
    /* MCA cluster 0, RXA, ADMAC 1: twelve 16-bit I/V sense channels. */
    NTASI_MCA_CAPTURE_SENSE = 0,
    /* MCA cluster 2, RXB, ADMAC 11: one 32-bit headset microphone channel. */
    NTASI_MCA_CAPTURE_MIC = 1,
    NTASI_MCA_CAPTURE_STREAM_COUNT = 2,
};

struct ntasi_mca_capture_desc {
    const char *name;
    uint32_t cluster;
    bool     unit_b;             /* false == RXA (0x200), true == RXB (0x400) */
    uint32_t admac_channel;      /* asserted odd */
    uint32_t channels;           /* 12 / 1 */
    uint32_t slot_mask;          /* 0xfff / 0x1 */
    uint32_t sample_bits;        /* 16 / 32 -- the ADT's RX sample width */
    uint32_t slot_width;         /* bits per TDM slot on this link */
    uint32_t bclk_ratio;         /* bit clocks per frame */
    uint32_t default_rate;
    bool     internal_bclk_loopback;
};

extern const struct ntasi_mca_capture_desc
    ntasi_mca_j414s_capture[NTASI_MCA_CAPTURE_STREAM_COUNT];

/* The RX SERDES unit offset within the cluster for a descriptor. */
uint32_t ntasi_mca_capture_serdes_offset(const struct ntasi_mca_capture_desc *d);

/* Number of TDM slots in the frame: bclk_ratio / slot_width. */
uint32_t ntasi_mca_capture_slots(const struct ntasi_mca_capture_desc *d);

/* Bytes per captured frame: channels * (sample_bits / 8). */
uint32_t ntasi_mca_capture_frame_bytes(const struct ntasi_mca_capture_desc *d);

/*
 * Re-derive the ADMAC channel from the cluster/unit and compare it against the
 * descriptor's hard-coded value, then confirm the result is a capture channel.
 * Returns NTASI_MCA_CAPTURE_ERR_DIRECTION on any mismatch.  Called from the
 * driver before every start and from a host test over the whole table.
 */
int ntasi_mca_capture_validate(const struct ntasi_mca_capture_desc *d);

/* ------------------------------------------------------------------------ */
/*  Register plans                                                          */
/* ------------------------------------------------------------------------ */

/*
 * A single register access.  `mask` of 0xffffffff is a plain write; anything
 * else is a read-modify-write of exactly those bits.  Emitting a plan as data
 * lets the host tests check the values without a hardware mock, and keeps the
 * driver's replay loop to four lines.
 */
struct ntasi_mca_capture_write {
    uint32_t offset; /* relative to the base named by the builder */
    uint32_t mask;
    uint32_t value;
};

#define NTASI_MCA_CAPTURE_MAX_PLAN 12u

/*
 * The RX SERDES configuration for one stream, as offsets relative to the
 * cluster base (i.e. cluster_window + ntasi_mca_cluster_offset(cluster)).
 *
 * Emits, in order:
 *   RX_SERDES_CONF   modify: NCHANS, WIDTH, SYNC_SEL, UNK1|UNK2|NO_DATA_FEEDBACK
 *   RX_SERDES_BITSTART  write 1   (I2S; the machine's DAI format is I2S|IB_IF)
 *   RX_SERDES_SLOTMASK + 0x0  write 0xffffffff
 *   RX_SERDES_SLOTMASK + 0x4  write ~crop_mask(slot_mask, channels)
 *   RX_SERDES_PORT   write 1 << cluster
 *
 * It deliberately does NOT touch SERDES_STATUS: enabling the unit is a
 * trigger-time action with its own ordering (the "early trigger" dance), and
 * mixing it into the configuration plan would make it possible to enable a
 * SERDES by replaying a configuration.
 */
int ntasi_mca_capture_build_serdes_plan(const struct ntasi_mca_capture_desc *d,
                                        struct ntasi_mca_capture_write *out,
                                        size_t capacity, size_t *out_count);

/*
 * The switch-window DMA adapter register for this stream: unit A uses
 * REG_DMA_ADAPTER_A(cluster), unit B uses _B.  `*out_offset` is relative to
 * the switch window base.
 */
int ntasi_mca_capture_dma_adapter(const struct ntasi_mca_capture_desc *d,
                                  uint32_t *out_offset, uint32_t *out_value);

/*
 * The ADMAC per-channel setup for this stream, as offsets relative to the
 * ADMAC window base.  Emits, in order:
 *   CHAN_CTL         write 0                 (rings out of reset)
 *   BUS_WIDTH        write word/frame sizes
 *   CHAN_FIFOCTL     write LIMIT/THRESHOLD
 *   CHAN_SRAM_CARVEOUT write the allocated block
 *   CHAN_INTSTATUS(irq_index)  write DESC_DONE|ERR   (clear whatever is latched)
 *   CHAN_INTMASK(irq_index)    write 0                (see below)
 *
 * INTMASK is written to zero on purpose.  This driver has no interrupt: every
 * AIC line in the audio subsystem is above 1019 and therefore illegal as a
 * GSIV under the GIC carrier, so the whole capture path is polled.  Leaving the
 * ADMAC's interrupt enabled would assert a level line at an AIC input nothing
 * is connected to, which is at best untidy and at worst a permanently asserted
 * source.  The report ring and the residue register are readable regardless of
 * the mask, which is what makes polling work at all.
 *
 * `word_bytes` comes from sample_bits/8 and `frame_words` is min(channels, 4),
 * matching what mca.c puts in the dmaengine slave config.
 */
int ntasi_mca_capture_build_admac_plan(const struct ntasi_mca_capture_desc *d,
                                       uint32_t irq_index, uint32_t carveout,
                                       struct ntasi_mca_capture_write *out,
                                       size_t capacity, size_t *out_count);

/*
 * The pre-start SERDES reset dance (mca_fe_early_trigger), as a plan over the
 * RX unit's CONF and STATUS registers, relative to the cluster base.  The
 * caller must insert the two documented delays: after the RST write, and after
 * the final SYNC_SEL write.  The step index of each delay is returned so the
 * driver's loop and the host test agree on where they are.
 */
#define NTASI_MCA_CAPTURE_TRIGGER_STEPS 5u
int ntasi_mca_capture_build_trigger_plan(const struct ntasi_mca_capture_desc *d,
                                         struct ntasi_mca_capture_write *out,
                                         size_t capacity, size_t *out_count,
                                         size_t *out_rst_delay_after,
                                         size_t *out_settle_delay_after);

/* The single SERDES_STATUS write that makes the receive unit live, and the one
 * that stops it.  Offsets are relative to the cluster base. */
void ntasi_mca_capture_serdes_enable(const struct ntasi_mca_capture_desc *d,
                                     struct ntasi_mca_capture_write *out);
void ntasi_mca_capture_serdes_disable(const struct ntasi_mca_capture_desc *d,
                                      struct ntasi_mca_capture_write *out);

/* ------------------------------------------------------------------------ */
/*  The TAS2764 side of the sense link                                      */
/* ------------------------------------------------------------------------ */

/*
 * The I/V sense slot programming lives in AppleTas2764Core: the per-amplifier
 * imon/vmon slots are in ntasi_tas2764_j414s_amps[] and TDM_CFG5/TDM_CFG6 are
 * emitted by ntasi_tas2764_build_init_script() when `enable_sense` is set,
 * which AppleMcaAmp.c already requests.  Nothing here re-programs an amplifier.
 *
 * What this function does is check the two descriptions agree: every amplifier's
 * imon and vmon slot must fall inside the twelve sense channels the ADT says
 * cluster 0 receives, no two amplifiers may claim the same one, and the mapping
 * must match speakersafetyd's is_chan/vs_chan == slot/2.  A mismatch means the
 * thermal model would read some other speaker's current, so it is a hard error
 * rather than a warning.
 *
 * `imon_slots` and `vmon_slots` are the raw DT slot numbers (0,2,4,...,22).
 */
int ntasi_mca_capture_check_sense_slots(const uint8_t *imon_slots,
                                        const uint8_t *vmon_slots, size_t count,
                                        uint32_t sense_channels);

#endif /* NTASI_APPLE_MCA_CAPTURE_CORE_H */
