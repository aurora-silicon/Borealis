/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_CAPTURE_CORE_H
#define NTASI_APPLE_AOP_CAPTURE_CORE_H

/*
 * AOP microphone capture ring + sample-format contract, host-testable seam.
 *
 * Clean-room C reimplementation of the stream constraints documented by
 * sound/soc/apple/aop_audio.rs (aop_pcm_open, aop_hw_params) and the ADMAC
 * slave configuration in drivers/dma/apple-admac.c, both at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  See LICENSES.md.
 *
 * The ADMAC *register* model is not duplicated here: it already exists and is
 * host-tested in ../AppleMcaAudio/AppleAdmacCore.{c,h}, which is
 * instance-agnostic.  This module adds only what is specific to the AOP
 * instance and to the microphone stream.
 *
 * THREE THINGS THAT ARE SILENT WHEN WRONG
 * ---------------------------------------
 *  1. The AOP ADMAC's IRQ *output* index is 2, not the audio ADMAC's 1
 *     (VERIFIED from the live ADT: admac-aop-audio irq-destination-index = 2).
 *     Arming index 1 masks and unmasks a register nothing reads.
 *  2. The channel is 1, and channel parity is the only direction control:
 *     odd => DEV_TO_MEM => capture.
 *  3. The AOP publishes exactly one format.  There is no rate conversion in
 *     the coprocessor: asking for anything but 48 kHz / 3 ch / f32 LE is an
 *     error, not a negotiation.
 *
 * NO FLOATING POINT IS USED.  The sample converters operate on the IEEE-754
 * bit patterns with integer arithmetic, because a Windows kernel-mode driver
 * may not touch the FPU without KeSaveExtendedProcessorState() and doing that
 * per buffer on a real-time audio path would be both slow and easy to get
 * wrong.
 *
 * No MMIO, no WDK dependency, no allocation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleAopAudioCore.h"

/* -- the one format the AOP offers -------------------------------------- */

enum ntasi_aop_sample_format {
    NTASI_AOP_FMT_FLOAT32_LE = 0, /* what the coprocessor produces */
    NTASI_AOP_FMT_PCM32_LE = 1,
    NTASI_AOP_FMT_PCM16_LE = 2,
};

/* Bytes per interleaved frame for `channels` 32-bit samples. */
uint32_t ntasi_aop_capture_frame_bytes(uint32_t channels);

/* Bytes per frame once converted to `format`. */
uint32_t ntasi_aop_capture_out_frame_bytes(uint32_t channels,
                                           enum ntasi_aop_sample_format format);

/*
 * Reject anything the AOP cannot produce.  48 kHz only, exactly 3 channels,
 * 32-bit float little-endian (aop_pcm_open's snd_pcm_hardware).
 */
int ntasi_aop_capture_format_check(uint32_t rate, uint32_t channels, uint32_t bits,
                                   bool is_float);

/* -- ring planning ------------------------------------------------------- */

/* The DART page size for dart-aop, VERIFIED from the live ADT (page-size 16384). */
#define NTASI_AOP_DART_PAGE_SIZE 16384u

/*
 * A ceiling on the cyclic ring.  It is expressed in DART pages because pages
 * are what the ring actually costs: every one of them is non-paged memory that
 * must be pinned for the lifetime of the stream and mapped into aop_dart
 * stream 10.
 *
 * CORRECTED (2026-07-30).  This used to be a flat 1 MiB, which was not a limit
 * at all: the largest request the two hardware clamps admit is
 * 16380 (0x4000 rounded down to a 12-byte frame) x 64 periods == 1,048,320
 * bytes, strictly under 1,048,576.  NTASI_AOP_ERR_CAPACITY was unreachable and
 * the ceiling was decorative.  16 pages == 262,144 bytes is a real bound and
 * still ~455 ms of the one format the AOP produces (48000 x 3 x 4 == 576,000
 * bytes per second) -- roughly five times the largest buffer a WaveRT capture
 * client asks for, and an order of magnitude more than the 10 ms period the
 * Windows audio engine actually uses.
 */
#define NTASI_AOP_CAPTURE_MAX_RING_PAGES 16u
#define NTASI_AOP_CAPTURE_MAX_RING_BYTES \
    (NTASI_AOP_CAPTURE_MAX_RING_PAGES * NTASI_AOP_DART_PAGE_SIZE)
#define NTASI_AOP_CAPTURE_MAX_PERIODS    64u

struct ntasi_aop_capture_plan {
    uint32_t rate;
    uint32_t channels;
    uint32_t frame_bytes;   /* channels * 4                              */
    uint32_t period_bytes;  /* a whole number of frames, 256..0x4000      */
    uint32_t period_frames;
    uint32_t periods;       /* >= 2                                      */
    uint32_t ring_bytes;    /* period_bytes * periods                    */
    uint32_t mapped_bytes;  /* ring_bytes rounded up to a DART page      */
};

/*
 * Fit a caller's request into the AOP's window.  `requested_period_bytes` is
 * rounded DOWN to a whole number of frames and then clamped into
 * [256, 0x4000]; a request that cannot be satisfied at all (fewer than 2
 * periods, or a ring past the ceiling) is an error rather than a silent
 * substitution, because an audio client that silently gets a different period
 * than it asked for produces glitches nobody can attribute.
 */
int ntasi_aop_capture_plan(uint32_t rate, uint32_t channels,
                           uint32_t requested_period_bytes, uint32_t requested_periods,
                           struct ntasi_aop_capture_plan *out);

/* -- ADMAC channel programming ------------------------------------------ */

/*
 * BUS_WIDTH for the microphone channel.  aop_hw_params sets
 * src_addr_width = 4 bytes (from the float32 format) and
 * src_port_window_size = 4, which apple-admac maps to
 * BUS_WIDTH_32BIT | BUS_WIDTH_FRAME_4_WORDS == 0x22.
 *
 * TRANSCRIBED, NOT UNDERSTOOD: the frame is declared as four words even though
 * the stream carries three channels.  apple-admac.c:768-772 describes the
 * field as out-of-band signalling of a word's position within a frame, so it
 * need not equal the channel count.  Asahi's value is used verbatim; changing
 * it is not a cleanup.
 */
#define NTASI_AOP_ADMAC_BUS_WIDTH_WORD_BYTES 4u
#define NTASI_AOP_ADMAC_BUS_WIDTH_FRAME_WORDS 4u

int ntasi_aop_capture_bus_width(uint32_t *out);
int ntasi_aop_capture_fifoctl(uint32_t *out);

/* The ADMAC channel and IRQ output index for the AOP microphone. */
uint32_t ntasi_aop_capture_channel(void);
uint32_t ntasi_aop_capture_irq_index(void);
bool     ntasi_aop_capture_channel_is_rx(uint32_t channel);

/*
 * Cyclic descriptor addressing, layered on ntasi_admac_cyclic_next_desc().
 * `submitted` is the running byte position modulo 2 * ring_bytes that
 * apple-admac keeps; the doubled modulus is how it distinguishes a full ring
 * from an empty one.
 */
int ntasi_aop_capture_next_descriptor(const struct ntasi_aop_capture_plan *plan,
                                      uint64_t ring_dva, uint64_t submitted,
                                      uint64_t *out_addr, uint32_t *out_length,
                                      uint64_t *out_next_submitted);

/*
 * Convert a completed-period count plus the channel's residue into a byte
 * position inside the ring, which is what an ACX/WaveRT position register
 * needs.  `residue` is the number of bytes the controller has NOT yet
 * transferred out of the descriptors it has been given.
 */
int ntasi_aop_capture_position(const struct ntasi_aop_capture_plan *plan,
                               uint64_t submitted, uint32_t residue,
                               uint32_t *out_position);

/* -- sample conversion (integer only) ------------------------------------ */

/*
 * IEEE-754 binary32 bit pattern -> a `frac_bits`-scaled two's-complement
 * integer, round-half-away-from-zero, saturating.  NaN becomes 0; infinities
 * saturate.  `frac_bits` is 31 for S32 and 15 for S16.
 */
int64_t ntasi_aop_f32_bits_to_scaled(uint32_t bits, unsigned int frac_bits);

int32_t ntasi_aop_f32_bits_to_s32(uint32_t bits);
int16_t ntasi_aop_f32_bits_to_s16(uint32_t bits);

/*
 * Convert `sample_count` little-endian float32 samples to `format`.
 * NTASI_AOP_FMT_FLOAT32_LE is a straight copy and exists so the caller can use
 * one code path for all three.  Returns the number of output bytes written.
 */
int ntasi_aop_capture_convert(const uint8_t *src, size_t src_bytes,
                              enum ntasi_aop_sample_format format, uint8_t *dst,
                              size_t dst_capacity, size_t *out_bytes);

#endif /* NTASI_APPLE_AOP_CAPTURE_CORE_H */
