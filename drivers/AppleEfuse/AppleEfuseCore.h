/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_EFUSE_CORE_H
#define NTASI_APPLE_EFUSE_CORE_H

/*
 * Apple SoC eFuse (nvmem) block model, host-testable seam.
 *
 * CLEAN-ROOM REIMPLEMENTATION: this file models documented Apple Silicon
 * eFuse register behavior. It was written from scratch after reading the
 * GPL-2.0-only Asahi Linux driver `drivers/nvmem/apple-efuses.c` *only* to
 * understand what the hardware does; no source text, identifiers,
 * comments, or file structure from that driver were copied.
 *
 * No MIT m1n1 source models a generic efuse/nvmem block reader:
 * `repos/m1n1/src` has no such driver (checked 2026-07-24). The only
 * efuse-adjacent code found, `kboot_atc.c`, reads specific ATC (USB4/
 * Thunderbolt PHY) calibration efuse *bit fields* at fixed, PHY-specific
 * MMIO addresses for DCO tuning -- a narrow, single-purpose consumer of a
 * *different* efuse instance's bits, not a general nvmem block driver, and
 * not reusable as a register-layout source for this generic block.
 *
 * ---- What the reference driver's behavior establishes ----
 *
 * The eFuse block is a plain, read-only, memory-mapped array of 32-bit
 * fuse words: word `i` lives at byte offset `4*i` from the block's MMIO
 * base, read with an ordinary 32-bit load (no command/status handshake, no
 * write path -- the reference material never writes this block). The
 * number of words available is exactly the mapped MMIO region's byte
 * length divided by 4 (i.e. platform/ACPI resource data, not a hardware
 * constant baked into the fuse block itself -- different eFuse block
 * instances on different SoCs/ACPI companions cover different address
 * ranges).
 *
 * This core therefore models exactly two things:
 *   1. word-index <-> byte-offset arithmetic and bounds checking against a
 *      caller-supplied word count (never a guessed size);
 *   2. a general bit-field extraction primitive over an in-memory array of
 *      already-read fuse words.
 *
 * (2) is an original addition, not observed reference-driver behavior --
 * the reference driver itself is a raw word-copy loop with no bit-field
 * logic. It exists because the documented *purpose* of an eFuse block is
 * to hold packed calibration/trim/identification values at arbitrary bit
 * offsets that do not necessarily align to a 32-bit word boundary; once a
 * caller has read the raw words (through the word-index API below), it
 * needs a correct, portable way to pull an N-bit field out of them. This
 * function is pure and independent of any particular chip's fuse map.
 *
 * Pure C, no MMIO/WDK dependencies: everything here is a value-in/
 * value-out transform, so it can be exhaustively unit tested without
 * mocking any hardware.
 */

#include <stdbool.h>
#include <stdint.h>

#define APPLE_EFUSE_WORD_SIZE 4u /* bytes per fuse word (32 bits) */

/* Maximum bit width apple_efuse_extract_bits() can return in a uint64_t. */
#define APPLE_EFUSE_MAX_EXTRACT_BITS 64u

/* Byte offset of fuse word `word_index` from the block's MMIO base. */
uint32_t apple_efuse_word_offset(uint32_t word_index);

/* Is `word_index` within a block of `word_count` words? `word_count` of 0
 * means "unknown/unconfigured size" and every index is reported invalid
 * (fail-closed, never assume a size that wasn't actually supplied). */
bool apple_efuse_word_index_is_valid(uint32_t word_index, uint32_t word_count);

/*
 * Is the half-open word range [start_word, start_word + word_span) within
 * a block of `word_count` words? Uses 64-bit arithmetic internally so a
 * pathological (start_word + word_span) sum cannot silently wrap a 32-bit
 * accumulator into a false "valid" result.
 */
bool apple_efuse_range_is_valid(uint32_t start_word, uint32_t word_span,
                                 uint32_t word_count);

/*
 * Byte-granular access helpers. The reference driver only ever transfers
 * whole 32-bit words (nvmem's stride/word_size are both configured as 4),
 * so a byte range must be word-aligned on both ends to be serviceable by
 * this hardware; non-aligned ranges are rejected rather than silently
 * read via a partial/misaligned access this hardware was never shown to
 * support.
 */
bool apple_efuse_byte_range_is_word_aligned(uint32_t byte_offset,
                                             uint32_t length);
uint32_t apple_efuse_byte_offset_to_word_index(uint32_t byte_offset);
uint32_t apple_efuse_bytes_to_word_count(uint32_t length);

/*
 * Extract a `bit_width`-bit (1..64) field starting at bit `bit_offset`
 * from an array of `word_count` little-endian-ordered 32-bit words (word 0
 * holds bits [0,31], word 1 holds bits [32,63], and so on -- matching the
 * word-index addressing above). Returns false (and sets *value to 0)
 * without reading past `words[word_count - 1]` if the request is
 * malformed (bit_width is 0 or exceeds APPLE_EFUSE_MAX_EXTRACT_BITS) or
 * would read outside the supplied array; returns true and sets *value on
 * success. `words` and `value` must not be NULL.
 */
bool apple_efuse_extract_bits(const uint32_t *words, uint32_t word_count,
                               uint32_t bit_offset, uint32_t bit_width,
                               uint64_t *value);

#endif
