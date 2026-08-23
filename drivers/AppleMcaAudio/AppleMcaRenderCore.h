/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_MCA_RENDER_CORE_H
#define NTASI_APPLE_MCA_RENDER_CORE_H

/*
 * The one J414s render stream -- six speaker amplifiers on MCA cluster 0, TXA,
 * ADMAC channel 0 -- and the exact register writes that configure it.
 *
 * Clean reimplementation of the transmit half of the GPL-2.0 Linux driver
 * sound/soc/apple/mca.c at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  The register arithmetic itself is
 * in AppleMcaCore.h -- which has modelled the TX side since the first commit
 * and has simply never been called -- and is used from here rather than
 * duplicated.  See LICENSES.md.
 *
 * ==========================================================================
 *                    THIS FILE CAN DESTROY THE SPEAKERS
 * ==========================================================================
 * AppleMcaCaptureCore.h opens with "RX ONLY, ALWAYS" and explains that
 * enabling cluster 0's TX SERDES or starting its even ADMAC channel would drive
 * six amplifiers that have no protection until the sense stream has armed the
 * thermal supervisor.  This file is the code that does exactly that, so the
 * protection is not a convention here -- it is in the type system.
 *
 * EVERY builder in this file takes a `struct ntasi_mca_render_auth` by value
 * and returns NTASI_MCA_RENDER_ERR_UNAUTHORISED unless it carries the live
 * magic.  The only function in the tree that produces that magic is
 * ntasi_mca_render_authorise(), whose sole input is the speaker-safety
 * supervisor's own answer to ntasi_spksafe_render_permitted().  There is no
 * other constructor, no default, and no "already authorised earlier" cache: a
 * token is minted from a timestamp and expires, so a caller cannot hold one
 * across a lease gap.
 *
 * The consequences, each pinned by a host test in
 * tests/AppleMcaRenderCoreTests.c:
 *
 *   - a zeroed token authorises nothing (magic 0 is not the live magic);
 *   - a token minted while the supervisor was unarmed authorises nothing;
 *   - a token minted while the supervisor was tripped authorises nothing;
 *   - a token minted more than NTASI_MCA_RENDER_AUTH_TTL_100NS ago authorises
 *     nothing, so "we were allowed 3 seconds ago" is not a permission;
 *   - no plan builder has a path that emits a write before checking.
 *
 * tests/test_j414s_av_memory_contract.py additionally asserts, statically over
 * the source, that `struct ntasi_mca_render_auth` is never brace-initialised or
 * memset outside ntasi_mca_render_authorise().  A token is therefore obtainable
 * only by asking the supervisor.
 *
 * ==========================================================================
 *                              THE TOPOLOGY
 * ==========================================================================
 * VERIFIED from the pinned live ADT capture (sha256 93d96b4a...), machine
 * checked by tools/verify-j414s-av-adt.py --section audio:
 *
 *   /arm-io/mca0/mca0a/audio-speaker      "audio-data,sn012776"
 *       TX mask 0x3f  (6 channels)   TX sample width 24 bits
 *       RX mask 0xfff (12 channels)  RX sample width 16 bits
 *       mca0a carries `internal-bclk-loopback`
 *       dma-channels: TX id 40 -> ADMAC 0,  RX id 41 -> ADMAC 1
 *
 * So the render stream and the I/V sense stream are the two halves of ONE
 * physical link: same cluster, same unit (A), same frame, same bit clock.  The
 * sense capture is the receive side of the speakers' own TDM bus, which is what
 * `internal-bclk-loopback` means and why the sense stream cannot run at a
 * different rate from the render stream.
 *
 * Two consequences that are easy to get wrong and are enforced here:
 *
 * 1. ONE DMA ADAPTER REGISTER SERVES BOTH DIRECTIONS.  The switch window has
 *    one REG_DMA_ADAPTER_A per cluster, and it carries TX_LSB_PAD (bits 4:0)
 *    *and* RX_MSB_PAD (bits 12:8).  TX is 24-bit (pad 8) and RX is 16-bit
 *    (pad 16), so the two directions need DIFFERENT pad values in the SAME
 *    register.  ntasi_mca_dma_adapter_value() computes both fields from a
 *    single width and is therefore WRONG for this link the moment render is
 *    enabled -- it would reprogram the sense side's pad to 8 and shift every
 *    I/V sample by 8 bits, silently scaling the thermal model's input by 256.
 *    ntasi_mca_render_dma_adapter_duplex() is the correct computation and is
 *    what the driver must use once both halves run.
 *
 * 2. THE FRAME IS SHARED.  bclk_ratio is 256 for the whole link.  TX uses
 *    32-bit slots (8 slots, mask 0x3f selects the first 6); RX uses 16-bit
 *    slots (16 slots, mask 0xfff selects the first 12).  Both are the same 256
 *    bit clocks.  A render descriptor whose bclk_ratio disagrees with the sense
 *    descriptor's is rejected by ntasi_mca_render_validate_against_sense().
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAdmacCore.h"
#include "AppleMcaCaptureCore.h"
#include "AppleMcaCore.h"
#include "AppleSpeakerSafetyCore.h"

enum ntasi_mca_render_status {
    NTASI_MCA_RENDER_OK = 0,
    NTASI_MCA_RENDER_ERR_ARGUMENT = -1,
    NTASI_MCA_RENDER_ERR_CAPACITY = -2,
    NTASI_MCA_RENDER_ERR_GEOMETRY = -3,
    NTASI_MCA_RENDER_ERR_DIRECTION = -4,
    NTASI_MCA_RENDER_ERR_RATE = -5,
    /* The token was absent, forged, stale, or minted from a supervisor that
     * was not permitting output. */
    NTASI_MCA_RENDER_ERR_UNAUTHORISED = -6,
    /* The render descriptor and the sense descriptor describe frames that
     * cannot coexist on one link. */
    NTASI_MCA_RENDER_ERR_LINK_MISMATCH = -7,
};

/* ------------------------------------------------------------------------ */
/*  The authorisation token                                                 */
/* ------------------------------------------------------------------------ */

/*
 * Not a secret and not a capability -- an unforgeable-by-accident marker whose
 * only purpose is to make "I checked the supervisor" a value that has to be
 * passed down the call chain rather than a comment somebody can delete.
 *
 * The magic is deliberately not 1, not 0 and not a plausible enum value, so a
 * struct that arrived by memset, by a partial designated initialiser, or from
 * uninitialised stack does not authorise anything.
 */
#define NTASI_MCA_RENDER_AUTH_MAGIC 0x52444752u /* 'RDGR' */

/*
 * How long a token stays valid.  Deliberately shorter than
 * NTASI_SPKSAFE_LEASE_MS (250 ms) so that a token can never outlive the lease
 * that justified it: by the time the supervisor would trip for a stale lease,
 * every token minted under it has already expired.
 */
#define NTASI_MCA_RENDER_AUTH_TTL_100NS (100u * 1000u * 10u) /* 100 ms */

struct ntasi_mca_render_auth {
    uint32_t magic;
    uint64_t minted_100ns;
};

/*
 * Mint a token, or don't.  The ONLY constructor.
 *
 * Returns NTASI_MCA_RENDER_OK and fills `out` with a live token when
 * ntasi_spksafe_render_permitted(sup, now_100ns) is true; otherwise clears
 * `out` to a token that authorises nothing and returns
 * NTASI_MCA_RENDER_ERR_UNAUTHORISED.  `out` is cleared on every failure path
 * including the argument checks, so a caller that ignores the return value
 * still cannot proceed.
 */
int ntasi_mca_render_authorise(const struct ntasi_spksafe_supervisor *sup,
                               uint64_t now_100ns,
                               struct ntasi_mca_render_auth *out);

/*
 * True when `auth` is live at `now_100ns`.  Exposed so the driver's DMA refill
 * path can re-check without re-minting, and so the tests can state the rule
 * directly.
 */
bool ntasi_mca_render_auth_valid(const struct ntasi_mca_render_auth *auth,
                                 uint64_t now_100ns);

/* ------------------------------------------------------------------------ */
/*  The stream                                                              */
/* ------------------------------------------------------------------------ */

struct ntasi_mca_render_desc {
    const char *name;
    uint32_t cluster;       /* 0 */
    bool     unit_b;        /* false == TXA (0x300), true == TXB (0x500) */
    uint32_t admac_channel; /* asserted EVEN -- this is the whole risk */
    uint32_t channels;      /* 6 */
    uint32_t slot_mask;     /* 0x3f */
    uint32_t sample_bits;   /* 24 -- the ADT's TX sample width */
    uint32_t slot_width;    /* 32 */
    uint32_t bclk_ratio;    /* 256, shared with the sense stream */
    uint32_t default_rate;  /* 48000 */
    bool     internal_bclk_loopback;
};

extern const struct ntasi_mca_render_desc ntasi_mca_j414s_render;

/* The TX SERDES unit offset within the cluster. */
uint32_t ntasi_mca_render_serdes_offset(const struct ntasi_mca_render_desc *d);

/* Number of TDM slots in the frame: bclk_ratio / slot_width. */
uint32_t ntasi_mca_render_slots(const struct ntasi_mca_render_desc *d);

/* Bytes per rendered frame: channels * (sample_bits / 8).  Note 24-bit samples
 * occupy three bytes on the bus but ADMAC moves whole words; see
 * ntasi_mca_render_admac_word_bytes(). */
uint32_t ntasi_mca_render_frame_bytes(const struct ntasi_mca_render_desc *d);

/*
 * The word size ADMAC transfers for this stream.  The SERDES consumes 24 valid
 * bits inside a 32-bit slot and the DMA adapter's TX_LSB_PAD absorbs the
 * difference, so memory carries 4-byte words, not 3.  Getting this wrong
 * misaligns every frame.
 */
uint32_t ntasi_mca_render_admac_word_bytes(const struct ntasi_mca_render_desc *d);

/*
 * Re-derive the ADMAC channel from cluster/unit, compare it against the
 * descriptor, and confirm the result is a MEM_TO_DEV channel.  Deliberately
 * the mirror image of ntasi_mca_capture_validate(): that one refuses an even
 * channel, this one refuses an odd one, and neither can be used to build the
 * other's plan.
 */
int ntasi_mca_render_validate(const struct ntasi_mca_render_desc *d);

/*
 * Both halves of one physical link have to agree.  Refuses unless the render
 * and sense descriptors name the same cluster, the same unit, the same
 * bclk_ratio and the same default rate, and unless their ADMAC channels are the
 * TX/RX pair of that unit.  This is what stops a render stream being configured
 * against a sense stream that is measuring a different bus.
 */
int ntasi_mca_render_validate_against_sense(const struct ntasi_mca_render_desc *r,
                                            const struct ntasi_mca_capture_desc *s);

/* ------------------------------------------------------------------------ */
/*  Register plans                                                          */
/* ------------------------------------------------------------------------ */

/* Same shape as the capture plans; reusing the type keeps the driver's replay
 * loop identical for both directions. */
typedef struct ntasi_mca_capture_write ntasi_mca_render_write;

#define NTASI_MCA_RENDER_MAX_PLAN 12u

/*
 * The TX SERDES configuration, as offsets relative to the cluster base.
 *
 * Emits, in order:
 *   TX_SERDES_CONF     modify: NCHANS, WIDTH, SYNC_SEL, UNK1|UNK2|UNK3
 *   TX_SERDES_BITSTART write 1                (I2S)
 *   TX_SERDES_SLOTMASK + 0x0 write 0xffffffff
 *   TX_SERDES_SLOTMASK + 0x4 write ~crop_mask(slot_mask, channels)
 *   TX_SERDES_SLOTMASK + 0x8 write 0xffffffff
 *   TX_SERDES_SLOTMASK + 0xc write ~slot_mask
 *
 * Note the TX register layout differs from RX and is NOT a renaming: TX has
 * CONF at 0x04 where RX has PORT, and four slot-mask words where RX has two.
 * There is no TX PORT register -- the transmit unit drives its own cluster's
 * port, which PORT_DATA_SEL selects separately.
 *
 * Like the capture builder, this deliberately does NOT touch SERDES_STATUS.
 * Enabling the unit is a trigger-time action, so a configuration replay can
 * never start the amplifiers.
 */
int ntasi_mca_render_build_serdes_plan(struct ntasi_mca_render_auth auth,
                                       const struct ntasi_mca_render_desc *d,
                                       ntasi_mca_render_write *out,
                                       size_t capacity, size_t *out_count);

/*
 * The switch-window port plumbing that makes the cluster's transmit data
 * actually leave the SoC.  Offsets are relative to the SWITCH window base for
 * PORT_* -- no: relative to the CLUSTER base, because PORT_ENABLES,
 * PORT_CLOCK_SEL and PORT_DATA_SEL live in the cluster page (0x600/0x604/0x608).
 *
 * Emits:
 *   PORT_DATA_SEL   write ntasi_mca_port_data_sel_txa(cluster)
 *   PORT_CLOCK_SEL  modify ntasi_mca_port_clock_sel(cluster)
 *   PORT_ENABLES    modify CLOCKS|TX_DATA set
 *
 * PORT_ENABLES_TX_DATA is the bit that connects the SERDES to the pins.  It is
 * the last thing enabled and the first thing cleared, and it is emitted only
 * here, so there is exactly one place in the driver that can open the pin path.
 */
int ntasi_mca_render_build_port_plan(struct ntasi_mca_render_auth auth,
                                     const struct ntasi_mca_render_desc *d,
                                     ntasi_mca_render_write *out,
                                     size_t capacity, size_t *out_count);

/* Clear PORT_ENABLES_TX_DATA.  Takes NO token: turning the amplifiers OFF must
 * never be gated on being allowed to turn them on, or a trip could not be
 * enforced.  This asymmetry is deliberate and is asserted by a test. */
void ntasi_mca_render_build_port_disable(const struct ntasi_mca_render_desc *d,
                                         ntasi_mca_render_write *out);

/*
 * The duplex DMA adapter value for a link that runs render and sense together.
 * TX_LSB_PAD comes from the render width, RX_MSB_PAD from the sense width, and
 * NCHANS from max(min(tx_ch,4), min(rx_ch,4)).
 *
 * `*out_offset` is relative to the switch window base.  Unit A only: a duplex
 * link is by definition one unit.
 */
int ntasi_mca_render_dma_adapter_duplex(const struct ntasi_mca_render_desc *r,
                                        const struct ntasi_mca_capture_desc *s,
                                        uint32_t *out_offset, uint32_t *out_value);

/*
 * The ADMAC per-channel setup for the render stream.  Same shape as the capture
 * builder, but BUS_WIDTH is computed from ntasi_mca_render_admac_word_bytes()
 * and the channel is even.
 */
int ntasi_mca_render_build_admac_plan(struct ntasi_mca_render_auth auth,
                                      const struct ntasi_mca_render_desc *d,
                                      uint32_t irq_index, uint32_t carveout,
                                      ntasi_mca_render_write *out,
                                      size_t capacity, size_t *out_count);

/*
 * The pre-start SERDES reset dance for the transmit unit (mca_fe_early_trigger).
 * Identical in shape to the capture version but over TX_SERDES_CONF.
 */
#define NTASI_MCA_RENDER_TRIGGER_STEPS 5u
int ntasi_mca_render_build_trigger_plan(struct ntasi_mca_render_auth auth,
                                        const struct ntasi_mca_render_desc *d,
                                        ntasi_mca_render_write *out,
                                        size_t capacity, size_t *out_count,
                                        size_t *out_rst_delay_after,
                                        size_t *out_settle_delay_after);

/* The single SERDES_STATUS write that makes the transmit unit live.  Requires a
 * token.  The disable takes none, for the same reason the port disable does
 * not. */
int ntasi_mca_render_serdes_enable(struct ntasi_mca_render_auth auth,
                                   const struct ntasi_mca_render_desc *d,
                                   ntasi_mca_render_write *out);
void ntasi_mca_render_serdes_disable(const struct ntasi_mca_render_desc *d,
                                     ntasi_mca_render_write *out);

/* ------------------------------------------------------------------------ */
/*  Format                                                                  */
/* ------------------------------------------------------------------------ */

/*
 * What the ACX render endpoint may advertise.
 *
 * The endpoint is STEREO even though the link carries six channels.  Windows
 * has no notion of "left woofer 1"; the six amplifiers are two woofers and one
 * tweeter per side, and the crossover/duplication is the driver's job.  The
 * host mix is 2 channels of 32-bit containers with 24 valid bits, matching the
 * TX sample width so no requantisation is needed on the way down.
 *
 * The rate list is deliberately ONE entry.  The sense stream shares this link's
 * bit clock, and the thermal model's block size (4096 frames) is tied to the
 * rate; letting the render endpoint pick 44100 would silently change the
 * model's time base.  48 kHz only, and the stream-create callback refuses
 * anything else rather than substituting.
 */
#define NTASI_MCA_RENDER_ENDPOINT_CHANNELS  2u
#define NTASI_MCA_RENDER_ENDPOINT_RATE      48000u
#define NTASI_MCA_RENDER_ENDPOINT_CONTAINER 32u
#define NTASI_MCA_RENDER_ENDPOINT_VALID     24u

int ntasi_mca_render_format_supported(uint32_t channels, uint32_t rate,
                                      uint32_t container_bits,
                                      uint32_t valid_bits);

/*
 * Map one stereo host frame onto the six amplifier slots.
 *
 * Slot order is the amplifier order in ntasi_tas2764_j414s_amps[], which the
 * live ADT pins: LW1, RW1, LT, RT, LW2, RW2.  Left-side amps take the left
 * host sample, right-side the right.  No crossover is applied: the tweeters get
 * the same wideband signal as the woofers.
 *
 * That is deliberately NOT what the hardware wants long term -- Apple applies a
 * crossover (800 Hz high-pass on tweeters, 2 Hz on woofers per SPEAKER_SAFETY.md
 * section 6) and this driver does not implement one.  Sending wideband content
 * to a tweeter is an EXCURSION risk that the thermal model does not model, so
 * this mapping is only safe underneath the -20 dB floor.  A host test asserts
 * the mapping and a comment in the driver refuses to raise the floor while it
 * stands.
 *
 * `in` is `frames` stereo pairs of int32 (24 valid bits, left-justified).
 * `out` is `frames * 6` int32 in slot order.
 */
int ntasi_mca_render_map_stereo_to_amps(const int32_t *in, size_t frames,
                                        int32_t *out, size_t out_capacity);

#endif /* NTASI_APPLE_MCA_RENDER_CORE_H */
