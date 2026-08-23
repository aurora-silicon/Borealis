/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_GENXML_PACK_H
#define NTASI_AGX_GENXML_PACK_H

/*
 * Apple AGX GPU genxml descriptor/command packing contract, host-testable
 * seam: a faithful C reimplementation of the bit-exact layouts that Mesa's
 * generated `agx_pack.h` (produced by `gen_pack.py` from `cmdbuf.xml`) packs
 * and unpacks. This is the "de-risk the honeykrisp Vulkan port" seam: prove
 * `agx_pack`-equivalent bit math on a strict C11 toolchain before the full
 * Mesa build exists in this tree.
 *
 * Source of truth (MIT, `$ASAHI/worktrees/
 * mesa-agx-failclosed-g15-g17`, read-only reference -- nothing in that
 * worktree is modified by this seam):
 *   - src/asahi/genxml/cmdbuf.xml           (the struct/field/enum spec)
 *   - src/asahi/genxml/agx_pack_header.h    (the packer's shared bit-math
 *     helpers: __gen_unpack_uint, __gen_pack_lod/__gen_unpack_lod,
 *     __gen_to_groups/__gen_from_groups)
 *   - src/asahi/genxml/gen_pack.py          (confirms the bit-placement
 *     semantics: a field at XML `start`/`size` contributes
 *     `(value & mask) << start` to a little-endian dword-concatenated
 *     integer, i.e. `cl[word] = (acc >> (32*word)) & 0xffffffff`)
 * Every struct/field/enum below cites the exact `cmdbuf.xml:LINE` it was
 * transcribed from. Nothing here is invented; where a genxml struct has
 * mode-dependent overlapping bit ranges (the union-like `Texture`/`PBE`
 * descriptors, whose extended qword means different things depending on
 * `Layout`/`Compressed`/`Extended`), it was deliberately left OUT of this
 * seam rather than modeled partially -- see the design-choice note in
 * README.md.
 *
 * Version scoping: everything below is the G13/G14 (M1/M2) genxml -- the
 * struct layouts pinned here are NOT known to be version-gated in
 * `cmdbuf.xml` (no `<gate>`/version predicate wraps any of the five structs
 * chosen), so this is the same set of bytes G15+/G17 would emit for these
 * particular control words too. Per drivers/AppleAgxGpu/README.md's
 * fail-closed rule, no G17-specific *fact* is asserted here regardless --
 * this seam only reimplements bit-placement math that is read directly out
 * of the MIT-licensed cmdbuf.xml, not a captured hardware value.
 *
 * Every `_packed` struct is exactly the genxml struct's `LENGTH` in bytes
 * (Mesa's `AGX_<NAME>_LENGTH`), pinned by `_Static_assert`. Wire bytes are
 * little-endian, matching `__gen_unpack_uint`'s `cl[word] << (32*word)`
 * dword concatenation (agx_pack_header.h:24-37).
 *
 * No MMIO/UEFI/WDK deps; pure functions over caller-owned buffers.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum ntasi_agx_pack_status {
    NTASI_AGX_PACK_OK = 0,
    NTASI_AGX_PACK_ERR_ARGUMENT = -1, /* NULL in/out pointer */
    NTASI_AGX_PACK_ERR_RANGE = -2,    /* a field value does not fit its bit width, or violates
                                        * an alignment/groups-encoding precondition (mirrors
                                        * Mesa's agx_genxml_validate_bounds / assert-on-shr /
                                        * __gen_to_groups "out of bounds" assert) */
    NTASI_AGX_PACK_ERR_TAG = -3,      /* unpack: the struct's forced/"exact" tag field (its
                                        * genxml `exact="..."` field, e.g. USC Control tag or a
                                        * Block Type) did not match the value this struct always
                                        * packs -- mirrors Mesa's agx_genxml_validate_exact() */
};

/* ============================================================================
 * 1. USC Shader -- cmdbuf.xml:699-706 (AGX_USC_SHADER, LENGTH 6 bytes)
 *
 * The pipeline/shader-binary control word appended to a USC (Unified Shader
 * Core) control stream -- Mesa emits it via `agx_pack(&linked->shader,
 * USC_SHADER, cfg)` (src/asahi/lib/agx_linker.c:184), the exact kind of
 * "USC/pipeline word" embedded in the WorkCommand descriptors this seam
 * de-risks. Tag byte is forced to USC Control "Shader" = 0x0d
 * (cmdbuf.xml:644).
 * ========================================================================= */

#define NTASI_AGX_USC_SHADER_LENGTH 6u

struct ntasi_agx_usc_shader_packed {
    uint8_t opaque[NTASI_AGX_USC_SHADER_LENGTH];
};

struct ntasi_agx_usc_shader {
    bool loads_varyings;  /* cmdbuf.xml:701, bit 8 */
    bool unk_1;            /* cmdbuf.xml:703, bit 9 */
    uint8_t unk_2;          /* cmdbuf.xml:704, bits [15:10], 0..63 */
    uint64_t code;          /* cmdbuf.xml:705, bits [47:16]; GPU VA, must be < 2^32 -- kept
                              * uint64_t (not uint32_t) to match Mesa's own struct field type
                              * for genxml "address" fields and to let callers/tests represent
                              * an out-of-range value instead of silently truncating one */
};

int ntasi_agx_pack_usc_shader(struct ntasi_agx_usc_shader_packed *out,
                              const struct ntasi_agx_usc_shader *in);
int ntasi_agx_unpack_usc_shader(struct ntasi_agx_usc_shader *out,
                                const struct ntasi_agx_usc_shader_packed *in);

/* ============================================================================
 * 2. CDM Launch Word 0 -- cmdbuf.xml:1022-1029 (AGX_CDM_LAUNCH_WORD_0, LENGTH 4)
 *
 * First control word of a Compute Data Master dispatch ("Launch") command --
 * the WorkCommand-embedded compute-dispatch control word. Register counts
 * use the `groups(N)` modifier (__gen_to_groups, agx_pack_header.h:64-82):
 * round the caller's count up to units of N, encoding "all groups" (2^length)
 * as 0. Block Type is forced to CDM Block Type "Launch" = 0 (cmdbuf.xml:1000).
 * ========================================================================= */

#define NTASI_AGX_CDM_LAUNCH_WORD_0_LENGTH 4u

struct ntasi_agx_cdm_launch_word_0_packed {
    uint8_t opaque[NTASI_AGX_CDM_LAUNCH_WORD_0_LENGTH];
};

/* Sampler states -- cmdbuf.xml:396-404 (enum "Sampler states"). Note value 5
 * is not assigned (matches the XML exactly; this is not an omission). */
enum ntasi_agx_sampler_states {
    NTASI_AGX_SAMPLER_STATES_0 = 0,
    NTASI_AGX_SAMPLER_STATES_4_COMPACT = 1,
    NTASI_AGX_SAMPLER_STATES_8_COMPACT = 2,
    NTASI_AGX_SAMPLER_STATES_12_COMPACT = 3,
    NTASI_AGX_SAMPLER_STATES_16_COMPACT = 4,
    NTASI_AGX_SAMPLER_STATES_8_EXTENDED = 6,
    NTASI_AGX_SAMPLER_STATES_16_EXTENDED = 7,
};

/* CDM Mode -- cmdbuf.xml:1007-1020 (enum "CDM Mode"). */
enum ntasi_agx_cdm_mode {
    NTASI_AGX_CDM_MODE_DIRECT = 0,
    NTASI_AGX_CDM_MODE_INDIRECT_GLOBAL = 1,
    NTASI_AGX_CDM_MODE_INDIRECT_LOCAL = 2,
};

struct ntasi_agx_cdm_launch_word_0 {
    uint32_t uniform_register_count;         /* cmdbuf.xml:1023, groups(64), field bits[3:1] */
    uint32_t texture_state_register_count;   /* cmdbuf.xml:1024, groups(8), field bits[8:4] */
    enum ntasi_agx_sampler_states sampler_state_register_count; /* cmdbuf.xml:1025, bits[11:9] */
    uint32_t preshader_register_count;       /* cmdbuf.xml:1026, groups(16), field bits[15:12] */
    enum ntasi_agx_cdm_mode mode;             /* cmdbuf.xml:1027, bits[28:27] */
};

int ntasi_agx_pack_cdm_launch_word_0(struct ntasi_agx_cdm_launch_word_0_packed *out,
                                     const struct ntasi_agx_cdm_launch_word_0 *in);
int ntasi_agx_unpack_cdm_launch_word_0(struct ntasi_agx_cdm_launch_word_0 *out,
                                       const struct ntasi_agx_cdm_launch_word_0_packed *in);

/* ============================================================================
 * 3. CDM Launch Word 1 -- cmdbuf.xml:1031-1033 (AGX_CDM_LAUNCH_WORD_1, LENGTH 4)
 *
 * Second control word of a compute dispatch: the 64-byte-aligned pipeline
 * (USC control-stream) GPU VA, packed with `modifier="shr(6)"`.
 * ========================================================================= */

#define NTASI_AGX_CDM_LAUNCH_WORD_1_LENGTH 4u

struct ntasi_agx_cdm_launch_word_1_packed {
    uint8_t opaque[NTASI_AGX_CDM_LAUNCH_WORD_1_LENGTH];
};

struct ntasi_agx_cdm_launch_word_1 {
    uint64_t pipeline; /* cmdbuf.xml:1032, bits[31:6] of (pipeline>>6); pipeline must be
                         * 64-byte aligned and < 2^32 (Mesa's own bound, agx_pack.h
                         * generated AGX_CDM_LAUNCH_WORD_1_pack bounds check) */
};

int ntasi_agx_pack_cdm_launch_word_1(struct ntasi_agx_cdm_launch_word_1_packed *out,
                                     const struct ntasi_agx_cdm_launch_word_1 *in);
int ntasi_agx_unpack_cdm_launch_word_1(struct ntasi_agx_cdm_launch_word_1 *out,
                                       const struct ntasi_agx_cdm_launch_word_1_packed *in);

/* ============================================================================
 * 4. Index List -- cmdbuf.xml:865-885 (AGX_INDEX_LIST, LENGTH 4)
 *
 * The Vertex Data Master (VDM) control word that opens a draw command
 * (`agx-hardware-contract.md`'s WorkCommand TA stream); a "small cmdbuf
 * control word" in the literal sense -- it is itself a bitfield describing
 * which of the variable-length words following it (buffer ptr, counts,
 * start, indirect buffer) are present. Block Type forced to VDM Block Type
 * "Index List" = 3 (cmdbuf.xml:743).
 * ========================================================================= */

#define NTASI_AGX_INDEX_LIST_LENGTH 4u

struct ntasi_agx_index_list_packed {
    uint8_t opaque[NTASI_AGX_INDEX_LIST_LENGTH];
};

/* Primitive -- cmdbuf.xml:63-73 (enum "Primitive"). Note the gaps (2,4,7,8,
 * 10,12,13 unassigned) match the XML exactly (RGX-style topology encoding,
 * not a contiguous 0..N enum). */
enum ntasi_agx_primitive {
    NTASI_AGX_PRIMITIVE_POINTS = 0,
    NTASI_AGX_PRIMITIVE_LINES = 1,
    NTASI_AGX_PRIMITIVE_LINE_STRIP = 3,
    NTASI_AGX_PRIMITIVE_LINE_LOOP = 5,
    NTASI_AGX_PRIMITIVE_TRIANGLES = 6,
    NTASI_AGX_PRIMITIVE_TRIANGLE_STRIP = 9,
    NTASI_AGX_PRIMITIVE_TRIANGLE_FAN = 11,
    NTASI_AGX_PRIMITIVE_QUADS = 14,
    NTASI_AGX_PRIMITIVE_QUAD_STRIP = 15,
};

/* Index size -- cmdbuf.xml:770-774 (enum "Index size"). */
enum ntasi_agx_index_size {
    NTASI_AGX_INDEX_SIZE_U8 = 0,
    NTASI_AGX_INDEX_SIZE_U16 = 1,
    NTASI_AGX_INDEX_SIZE_U32 = 2,
};

struct ntasi_agx_index_list {
    uint8_t index_buffer_hi;             /* cmdbuf.xml:866, bits[7:0] */
    enum ntasi_agx_primitive primitive;   /* cmdbuf.xml:867, bits[15:8] */
    bool restart_enable;                  /* cmdbuf.xml:868, bit 16 */
    enum ntasi_agx_index_size index_size; /* cmdbuf.xml:869, bits[19:17] */
    bool index_buffer_size_present;       /* cmdbuf.xml:871, bit 20 */
    bool index_buffer_present;            /* cmdbuf.xml:872, bit 21 */
    bool index_count_present;             /* cmdbuf.xml:875, bit 22 */
    bool instance_count_present;          /* cmdbuf.xml:876, bit 23 */
    bool start_present;                   /* cmdbuf.xml:877, bit 24 */
    bool unk_1_present;                   /* cmdbuf.xml:879, bit 25 */
    bool indirect_buffer_present;         /* cmdbuf.xml:880, bit 26 */
    bool unk_2_present;                   /* cmdbuf.xml:882, bit 27 */
};

int ntasi_agx_pack_index_list(struct ntasi_agx_index_list_packed *out,
                              const struct ntasi_agx_index_list *in);
int ntasi_agx_unpack_index_list(struct ntasi_agx_index_list *out,
                                const struct ntasi_agx_index_list_packed *in);

/* ============================================================================
 * 5. Sampler -- cmdbuf.xml:355-370 (AGX_SAMPLER, LENGTH 8)
 *
 * The texture-sampler descriptor bound via a "USC Sampler" pointer
 * (cmdbuf.xml:675-681); the seam's texture-adjacent descriptor. Exercises
 * the `lod` custom type's 4:6 fixed-point encode/clamp
 * (`__gen_pack_lod`/`__gen_unpack_lod`, agx_pack_header.h:43-54) and the
 * `log2` modifier (`maximum_anisotropy`), in addition to plain enum/bool
 * bitfields.
 * ========================================================================= */

#define NTASI_AGX_SAMPLER_LENGTH 8u

struct ntasi_agx_sampler_packed {
    uint8_t opaque[NTASI_AGX_SAMPLER_LENGTH];
};

/* Filter -- cmdbuf.xml:349-353. */
enum ntasi_agx_filter {
    NTASI_AGX_FILTER_NEAREST = 0,
    NTASI_AGX_FILTER_LINEAR = 1,
    NTASI_AGX_FILTER_BICUBIC = 2,
};

/* Mip filter -- cmdbuf.xml:336-340. */
enum ntasi_agx_mip_filter {
    NTASI_AGX_MIP_FILTER_NONE = 0,
    NTASI_AGX_MIP_FILTER_NEAREST = 1,
    NTASI_AGX_MIP_FILTER_LINEAR = 2,
};

/* Wrap -- cmdbuf.xml:327-334. */
enum ntasi_agx_wrap {
    NTASI_AGX_WRAP_CLAMP_TO_EDGE = 0,
    NTASI_AGX_WRAP_REPEAT = 1,
    NTASI_AGX_WRAP_MIRRORED_REPEAT = 2,
    NTASI_AGX_WRAP_CLAMP_TO_BORDER = 3,
    NTASI_AGX_WRAP_CLAMP_GL = 4,
    NTASI_AGX_WRAP_MIRRORED_CLAMP_TO_EDGE = 5,
};

/* Compare func -- cmdbuf.xml:29-38 (note: distinct encoding from "ZS Func",
 * cmdbuf.xml:16-27 -- Sampler uses THIS enum, Lequal=0). */
enum ntasi_agx_compare_func {
    NTASI_AGX_COMPARE_FUNC_LEQUAL = 0,
    NTASI_AGX_COMPARE_FUNC_GEQUAL = 1,
    NTASI_AGX_COMPARE_FUNC_LESS = 2,
    NTASI_AGX_COMPARE_FUNC_GREATER = 3,
    NTASI_AGX_COMPARE_FUNC_EQUAL = 4,
    NTASI_AGX_COMPARE_FUNC_NOT_EQUAL = 5,
    NTASI_AGX_COMPARE_FUNC_ALWAYS = 6,
    NTASI_AGX_COMPARE_FUNC_NEVER = 7,
};

/* Border colour -- cmdbuf.xml:342-347. */
enum ntasi_agx_border_colour {
    NTASI_AGX_BORDER_COLOUR_TRANSPARENT_BLACK = 0,
    NTASI_AGX_BORDER_COLOUR_OPAQUE_BLACK = 1,
    NTASI_AGX_BORDER_COLOUR_OPAQUE_WHITE = 2,
    NTASI_AGX_BORDER_COLOUR_CUSTOM = 3,
};

struct ntasi_agx_sampler {
    float minimum_lod;    /* cmdbuf.xml:356, bits[9:0], 4:6 fixed point, clamped [0,14] */
    float maximum_lod;    /* cmdbuf.xml:357, bits[19:10] */
    uint32_t maximum_anisotropy; /* cmdbuf.xml:358, bits[22:20], power of two, 1..128 */
    enum ntasi_agx_filter magnify;      /* cmdbuf.xml:359, bits[24:23] */
    enum ntasi_agx_filter minify;       /* cmdbuf.xml:360, bits[26:25] */
    enum ntasi_agx_mip_filter mip_filter; /* cmdbuf.xml:361, bits[28:27] */
    enum ntasi_agx_wrap wrap_s;          /* cmdbuf.xml:362, bits[31:29] */
    enum ntasi_agx_wrap wrap_t;          /* cmdbuf.xml:363, bits[34:32] */
    enum ntasi_agx_wrap wrap_r;          /* cmdbuf.xml:364, bits[37:35] */
    bool pixel_coordinates;              /* cmdbuf.xml:365, bit 38 */
    enum ntasi_agx_compare_func compare_func; /* cmdbuf.xml:366, bits[41:39] */
    bool compare_enable;                 /* cmdbuf.xml:367, bit 42 */
    enum ntasi_agx_border_colour border_colour; /* cmdbuf.xml:368, bits[56:55] */
    bool seamful_cube_maps;              /* cmdbuf.xml:369, bit 57 */
};

int ntasi_agx_pack_sampler(struct ntasi_agx_sampler_packed *out,
                           const struct ntasi_agx_sampler *in);
int ntasi_agx_unpack_sampler(struct ntasi_agx_sampler *out,
                             const struct ntasi_agx_sampler_packed *in);

#endif
