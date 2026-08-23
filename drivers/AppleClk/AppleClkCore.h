/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_CLK_CORE_H
#define NTASI_APPLE_CLK_CORE_H

/*
 * Apple MCA (audio) clock-switch mux contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/clk.c, clk.h).
 * m1n1's clk.c does exactly one thing: for every 4-byte mux register in the
 * `/arm-io/mca-switch` ADT node's `reg` window, it read-modify-writes a
 * 4-bit field so that mux `i` selects NCO (numerically-controlled
 * oscillator) `NCO_BASE + min(NUM_NCOS - 1, i)`:
 *
 *   clk.c:9    #define CLK_MUX GENMASK(27, 24)
 *   clk.c:11   #define NCO_BASE 5
 *   clk.c:12   #define NUM_NCOS 5
 *   clk.c:14-37 void clk_set_mca_muxes(void):
 *     clk.c:17  int node = adt_path_offset_trace(adt, "/arm-io/mca-switch", path);
 *     clk.c:25  adt_get_reg(adt, path, "reg", 2, &mca_clk_base, &mca_clk_size);
 *     clk.c:33-34
 *       for (i = 0; i < (mca_clk_size / 4); i++)
 *           mask32(mca_clk_base + 4 * i, CLK_MUX,
 *                  FIELD_PREP(CLK_MUX, NCO_BASE + min(NUM_NCOS - 1, i)));
 *
 * GENMASK/FIELD_PREP/min are m1n1 utility macros (repos/m1n1/src/types.h:54-57,
 * repos/m1n1/src/utils.h:25). GENMASK(27,24) == 0x0F000000 (bits 27:24, a
 * 4-bit field whose lowest set bit -- the FIELD_PREP/FIELD_GET shift -- is
 * bit 24). `mask32(addr, clear, set)` (repos/m1n1/src/utils.h:133-142) reads
 * the register, then writes `(old & ~clear) | set` -- i.e. clk_set_mca_muxes
 * performs a read-modify-write per mux register, not a blind overwrite.
 *
 * This seam models the pure arithmetic: the CLK_MUX field position, the
 * NCO_BASE/NUM_NCOS constants, the per-index NCO selection
 * (NCO_BASE + min(NUM_NCOS - 1, i)), the FIELD_PREP encoding of that NCO
 * index into bits 27:24, the resulting read-modify-write register value, the
 * per-mux register byte offset (4*i), and the mux count derived from an ADT
 * `reg` size (size/4) -- exactly what clk_set_mca_muxes computes, with no
 * MMIO/ADT/WDK dependency. The physical `mca_clk_base` MMIO window itself
 * (an ADT/ACPI fact) and the actual register I/O are NOT modeled here; see
 * AppleClk.c/.h for the (stubbed, NEEDS-HARDWARE) KMDF glue that would
 * eventually supply them.
 */

#include <stddef.h>
#include <stdint.h>

/* clk.c:9 -- CLK_MUX = GENMASK(27, 24): bits 27:24, a 4-bit field. Lowest set
 * bit (bit 24) is the FIELD_PREP/FIELD_GET shift (types.h:56-57's
 * _FIELD_LSB). */
#define NTASI_CLK_MCA_MUX_FIELD       0x0F000000u
#define NTASI_CLK_MCA_MUX_FIELD_SHIFT 24u

/* clk.c:11-12. */
#define NTASI_CLK_MCA_NCO_BASE 5u
#define NTASI_CLK_MCA_NUM_NCOS 5u

/* clk.c:34: `mca_clk_base + 4 * i` -- each mux register is 4 bytes (u32),
 * one per NCO-selectable audio clock switch input. */
#define NTASI_CLK_MCA_MUX_STRIDE 4u

_Static_assert(NTASI_CLK_MCA_MUX_FIELD == (0xFu << NTASI_CLK_MCA_MUX_FIELD_SHIFT),
               "CLK_MUX = GENMASK(27,24) (clk.c:9)");

/* The highest NCO index clk_set_mca_muxes can ever select is
 * NCO_BASE + (NUM_NCOS - 1) = 5 + 4 = 9, which must fit the 4-bit CLK_MUX
 * field (max representable value 15) without FIELD_PREP silently masking
 * off high bits. Pinning this as a compile-time fact, not an assumption. */
_Static_assert((NTASI_CLK_MCA_NCO_BASE + (NTASI_CLK_MCA_NUM_NCOS - 1u)) <= 0xFu,
               "highest NCO index must fit the 4-bit CLK_MUX field (clk.c:9,11,12,34)");

/*
 * NCO index clk_set_mca_muxes selects for mux register `mux_index` (the loop
 * variable `i`, clk.c:33-34): NCO_BASE + min(NUM_NCOS - 1, mux_index).
 * Saturates at NCO_BASE + NUM_NCOS - 1 for mux_index >= NUM_NCOS - 1, exactly
 * matching m1n1's `min()` (repos/m1n1/src/utils.h:25).
 */
unsigned ntasi_clk_mca_nco_index(unsigned mux_index);

/*
 * FIELD_PREP(CLK_MUX, ntasi_clk_mca_nco_index(mux_index)) (clk.c:34): the raw
 * bits[27:24] value the selected NCO index encodes to. _FIELD_LSB(CLK_MUX)
 * is 1<<24 (a power of two), so FIELD_PREP's "multiply by lowest set bit,
 * then mask" (types.h:56) is equivalent to "shift left by the field's shift,
 * then mask", which is what this computes.
 */
uint32_t ntasi_clk_mca_mux_field_value(unsigned mux_index);

/*
 * The value mask32() (repos/m1n1/src/utils.h:133-142) writes back for mux
 * register `mux_index` given its current contents `old_reg`:
 *   (old_reg & ~CLK_MUX) | ntasi_clk_mca_mux_field_value(mux_index)
 * Every bit outside CLK_MUX is preserved; the read-modify-write is why the
 * caller must supply the register's current value rather than this function
 * inventing one.
 */
uint32_t ntasi_clk_mca_mux_write_value(uint32_t old_reg, unsigned mux_index);

/* Byte offset of mux register `mux_index` from `mca_clk_base` (clk.c:34:
 * `mca_clk_base + 4 * i`). */
uint64_t ntasi_clk_mca_mux_offset(unsigned mux_index);

/* Number of 4-byte mux registers described by an ADT `reg` window of
 * `reg_size` bytes (clk.c:33: `mca_clk_size / 4`), truncating exactly as
 * m1n1's unsigned integer division does for a reg_size not a multiple of 4. */
uint64_t ntasi_clk_mca_mux_count(uint64_t reg_size);

#endif /* NTASI_APPLE_CLK_CORE_H */
