/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_genxml_pack.h"

/*
 * Shared bit-math helpers, ported from
 * mesa-agx-failclosed-g15-g17/src/asahi/genxml/agx_pack_header.h (MIT). Each
 * cites the exact lines it reimplements. A single uint64_t accumulator
 * suffices: every struct pinned here is <= 8 bytes (64 bits), and
 * gen_pack.py's own bit-placement rule is that a field at XML `start`/`size`
 * contributes `(value & mask) << start` to a little-endian dword-
 * concatenated integer -- i.e. exactly a 64-bit little-endian load/store.
 */

/* Load/store `n` (<=8) little-endian bytes, matching __gen_unpack_uint's
 * `cl[word] << (32*word)` dword concatenation (agx_pack_header.h:24-37) at
 * byte granularity. */
static uint64_t load_le(const uint8_t *buf, size_t n)
{
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++)
        v |= (uint64_t)buf[i] << (8 * i);
    return v;
}

static void store_le(uint8_t *buf, size_t n, uint64_t v)
{
    for (size_t i = 0; i < n; i++)
        buf[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t field_get(uint64_t word, unsigned start, unsigned size)
{
    uint64_t mask = (size >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << size) - 1);
    return (word >> start) & mask;
}

/* Caller guarantees `value` fits `size` bits (validated by each pack function
 * before calling this); this only places already-validated bits. */
static void field_put(uint64_t *word, unsigned start, unsigned size, uint64_t value)
{
    uint64_t mask = (size >= 64) ? ~(uint64_t)0 : (((uint64_t)1 << size) - 1);
    *word |= (value & mask) << start;
}

/*
 * __gen_to_groups / __gen_from_groups -- agx_pack_header.h:64-89. The
 * `modifier="groups(N)"` encoding: round the caller's count up to units of
 * N, with the all-zero encoding reserved to mean "the maximum representable
 * number of groups" (so a caller can never legitimately encode zero groups).
 * Returns false where Mesa's generator would fail its `assert(groups <
 * (1u << length))` / `assert(groups >= 1)" (agx_pack_header.h:78-79) --
 * this seam fails closed (a return code) instead of aborting.
 */
static bool to_groups(uint32_t value, uint32_t group_size, uint32_t length, uint32_t *out)
{
    uint32_t groups;

    if (value == 0) {
        *out = 1;
        return true;
    }

    groups = (value + group_size - 1) / group_size; /* DIV_ROUND_UP */

    if (groups == ((uint32_t)1 << length)) {
        *out = 0; /* the 0 encoding means "all" */
        return true;
    }
    if (groups >= ((uint32_t)1 << length) || groups < 1)
        return false;

    *out = groups;
    return true;
}

static uint32_t from_groups(uint32_t value, uint32_t group_size, uint32_t length)
{
    return group_size * (value ? value : ((uint32_t)1 << length));
}

/* __gen_pack_lod / __gen_unpack_lod -- agx_pack_header.h:43-54. LODs are 4:6
 * fixed point (6 fractional bits); pack clamps to [0.0, 14.0] exactly like
 * Mesa's CLAMP (never an error -- matches the generated packer, which always
 * clamps rather than rejecting). */
static uint32_t pack_lod(float f)
{
    float scaled = f * (float)(1 << 6);
    if (scaled < 0.0f)
        scaled = 0.0f;
    if (scaled > 0x380)
        scaled = 0x380;
    return (uint32_t)scaled;
}

static float unpack_lod(uint32_t raw)
{
    return ((float)raw) / (float)(1 << 6);
}

/* modifier="log2" -- pack asserts IS_POT_NONZERO (agx_pack_header.h /
 * gen_pack.py emit_pack_function); this seam fails closed instead. */
static bool is_pow2_nonzero(uint32_t v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

static unsigned log2_u32(uint32_t v)
{
    unsigned r = 0;
    while (v > 1) {
        v >>= 1;
        r++;
    }
    return r;
}

/* ============================================================================
 * 1. USC Shader -- cmdbuf.xml:699-706
 * ========================================================================= */

#define USC_CONTROL_SHADER_TAG 0x0du /* cmdbuf.xml:644, enum "USC Control" value "Shader" */

int ntasi_agx_pack_usc_shader(struct ntasi_agx_usc_shader_packed *out,
                              const struct ntasi_agx_usc_shader *in)
{
    uint64_t word = 0;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;
    if (in->unk_2 > 0x3fu)                 /* 6 bits, cmdbuf.xml:704 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint64_t)in->code > 0xffffffffull) /* 32 bits, cmdbuf.xml:705 */
        return NTASI_AGX_PACK_ERR_RANGE;

    field_put(&word, 0, 8, USC_CONTROL_SHADER_TAG);
    field_put(&word, 8, 1, in->loads_varyings ? 1 : 0);
    field_put(&word, 9, 1, in->unk_1 ? 1 : 0);
    field_put(&word, 10, 6, in->unk_2);
    field_put(&word, 16, 32, in->code);

    store_le(out->opaque, NTASI_AGX_USC_SHADER_LENGTH, word);
    return NTASI_AGX_PACK_OK;
}

int ntasi_agx_unpack_usc_shader(struct ntasi_agx_usc_shader *out,
                                const struct ntasi_agx_usc_shader_packed *in)
{
    uint64_t word;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;

    word = load_le(in->opaque, NTASI_AGX_USC_SHADER_LENGTH);

    if (field_get(word, 0, 8) != USC_CONTROL_SHADER_TAG)
        return NTASI_AGX_PACK_ERR_TAG;

    out->loads_varyings = field_get(word, 8, 1) != 0;
    out->unk_1 = field_get(word, 9, 1) != 0;
    out->unk_2 = (uint8_t)field_get(word, 10, 6);
    out->code = field_get(word, 16, 32);
    return NTASI_AGX_PACK_OK;
}

/* ============================================================================
 * 2. CDM Launch Word 0 -- cmdbuf.xml:1022-1029
 * ========================================================================= */

#define CDM_BLOCK_TYPE_LAUNCH 0u /* cmdbuf.xml:1000, enum "CDM Block Type" value "Launch" */

int ntasi_agx_pack_cdm_launch_word_0(struct ntasi_agx_cdm_launch_word_0_packed *out,
                                     const struct ntasi_agx_cdm_launch_word_0 *in)
{
    uint64_t word = 0;
    uint32_t uniform_enc, texture_enc, preshader_enc;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;

    /* groups(64), 3-bit field: cmdbuf.xml:1023 */
    if (!to_groups(in->uniform_register_count, 64, 3, &uniform_enc))
        return NTASI_AGX_PACK_ERR_RANGE;
    /* groups(8), 5-bit field: cmdbuf.xml:1024 */
    if (!to_groups(in->texture_state_register_count, 8, 5, &texture_enc))
        return NTASI_AGX_PACK_ERR_RANGE;
    /* groups(16), 4-bit field: cmdbuf.xml:1026 */
    if (!to_groups(in->preshader_register_count, 16, 4, &preshader_enc))
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->sampler_state_register_count > 0x7u) /* 3 bits, cmdbuf.xml:1025 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->mode > 0x3u) /* 2 bits, cmdbuf.xml:1027 */
        return NTASI_AGX_PACK_ERR_RANGE;

    field_put(&word, 1, 3, uniform_enc);
    field_put(&word, 4, 5, texture_enc);
    field_put(&word, 9, 3, (uint32_t)in->sampler_state_register_count);
    field_put(&word, 12, 4, preshader_enc);
    field_put(&word, 27, 2, (uint32_t)in->mode);
    field_put(&word, 29, 3, CDM_BLOCK_TYPE_LAUNCH);

    store_le(out->opaque, NTASI_AGX_CDM_LAUNCH_WORD_0_LENGTH, word);
    return NTASI_AGX_PACK_OK;
}

int ntasi_agx_unpack_cdm_launch_word_0(struct ntasi_agx_cdm_launch_word_0 *out,
                                       const struct ntasi_agx_cdm_launch_word_0_packed *in)
{
    uint64_t word;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;

    word = load_le(in->opaque, NTASI_AGX_CDM_LAUNCH_WORD_0_LENGTH);

    if (field_get(word, 29, 3) != CDM_BLOCK_TYPE_LAUNCH)
        return NTASI_AGX_PACK_ERR_TAG;

    out->uniform_register_count = from_groups((uint32_t)field_get(word, 1, 3), 64, 3);
    out->texture_state_register_count = from_groups((uint32_t)field_get(word, 4, 5), 8, 5);
    out->sampler_state_register_count =
        (enum ntasi_agx_sampler_states)field_get(word, 9, 3);
    out->preshader_register_count = from_groups((uint32_t)field_get(word, 12, 4), 16, 4);
    out->mode = (enum ntasi_agx_cdm_mode)field_get(word, 27, 2);
    return NTASI_AGX_PACK_OK;
}

/* ============================================================================
 * 3. CDM Launch Word 1 -- cmdbuf.xml:1031-1033
 * ========================================================================= */

int ntasi_agx_pack_cdm_launch_word_1(struct ntasi_agx_cdm_launch_word_1_packed *out,
                                     const struct ntasi_agx_cdm_launch_word_1 *in)
{
    uint64_t word = 0;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;
    if (in->pipeline > 0xffffffffull) /* Mesa's own bound: generated
                                        * AGX_CDM_LAUNCH_WORD_1_pack validates
                                        * pipeline < 0x100000000ull */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((in->pipeline & 0x3full) != 0) /* shr(6): low 6 bits must be zero */
        return NTASI_AGX_PACK_ERR_RANGE;

    /* modifier="shr(6)", 26-bit field at bit 6 (cmdbuf.xml:1032): encode
     * pipeline>>6 at bit position 6. Bits [5:0] of the output stay zero,
     * reproducing Mesa's generated fast path byte-for-byte (it instead packs
     * the raw (already low-6-zero) pipeline directly across bits [31:0] --
     * algebraically identical once the low 6 bits are confirmed zero). */
    field_put(&word, 6, 26, in->pipeline >> 6);

    store_le(out->opaque, NTASI_AGX_CDM_LAUNCH_WORD_1_LENGTH, word);
    return NTASI_AGX_PACK_OK;
}

int ntasi_agx_unpack_cdm_launch_word_1(struct ntasi_agx_cdm_launch_word_1 *out,
                                       const struct ntasi_agx_cdm_launch_word_1_packed *in)
{
    uint64_t word;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;

    word = load_le(in->opaque, NTASI_AGX_CDM_LAUNCH_WORD_1_LENGTH);
    out->pipeline = field_get(word, 6, 26) << 6;
    return NTASI_AGX_PACK_OK;
}

/* ============================================================================
 * 4. Index List -- cmdbuf.xml:865-885
 * ========================================================================= */

#define VDM_BLOCK_TYPE_INDEX_LIST 3u /* cmdbuf.xml:743, enum "VDM Block Type" value "Index List" */

int ntasi_agx_pack_index_list(struct ntasi_agx_index_list_packed *out,
                              const struct ntasi_agx_index_list *in)
{
    uint64_t word = 0;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;
    if ((uint32_t)in->primitive > 0xffu)   /* 8 bits, cmdbuf.xml:867 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->index_size > 0x7u)   /* 3 bits, cmdbuf.xml:869 */
        return NTASI_AGX_PACK_ERR_RANGE;

    field_put(&word, 0, 8, in->index_buffer_hi);
    field_put(&word, 8, 8, (uint32_t)in->primitive);
    field_put(&word, 16, 1, in->restart_enable ? 1 : 0);
    field_put(&word, 17, 3, (uint32_t)in->index_size);
    field_put(&word, 20, 1, in->index_buffer_size_present ? 1 : 0);
    field_put(&word, 21, 1, in->index_buffer_present ? 1 : 0);
    field_put(&word, 22, 1, in->index_count_present ? 1 : 0);
    field_put(&word, 23, 1, in->instance_count_present ? 1 : 0);
    field_put(&word, 24, 1, in->start_present ? 1 : 0);
    field_put(&word, 25, 1, in->unk_1_present ? 1 : 0);
    field_put(&word, 26, 1, in->indirect_buffer_present ? 1 : 0);
    field_put(&word, 27, 1, in->unk_2_present ? 1 : 0);
    field_put(&word, 29, 3, VDM_BLOCK_TYPE_INDEX_LIST);

    store_le(out->opaque, NTASI_AGX_INDEX_LIST_LENGTH, word);
    return NTASI_AGX_PACK_OK;
}

int ntasi_agx_unpack_index_list(struct ntasi_agx_index_list *out,
                                const struct ntasi_agx_index_list_packed *in)
{
    uint64_t word;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;

    word = load_le(in->opaque, NTASI_AGX_INDEX_LIST_LENGTH);

    if (field_get(word, 29, 3) != VDM_BLOCK_TYPE_INDEX_LIST)
        return NTASI_AGX_PACK_ERR_TAG;

    out->index_buffer_hi = (uint8_t)field_get(word, 0, 8);
    out->primitive = (enum ntasi_agx_primitive)field_get(word, 8, 8);
    out->restart_enable = field_get(word, 16, 1) != 0;
    out->index_size = (enum ntasi_agx_index_size)field_get(word, 17, 3);
    out->index_buffer_size_present = field_get(word, 20, 1) != 0;
    out->index_buffer_present = field_get(word, 21, 1) != 0;
    out->index_count_present = field_get(word, 22, 1) != 0;
    out->instance_count_present = field_get(word, 23, 1) != 0;
    out->start_present = field_get(word, 24, 1) != 0;
    out->unk_1_present = field_get(word, 25, 1) != 0;
    out->indirect_buffer_present = field_get(word, 26, 1) != 0;
    out->unk_2_present = field_get(word, 27, 1) != 0;
    return NTASI_AGX_PACK_OK;
}

/* ============================================================================
 * 5. Sampler -- cmdbuf.xml:355-370
 * ========================================================================= */

int ntasi_agx_pack_sampler(struct ntasi_agx_sampler_packed *out,
                           const struct ntasi_agx_sampler *in)
{
    uint64_t word = 0;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;
    if (!is_pow2_nonzero(in->maximum_anisotropy) || in->maximum_anisotropy > 128u)
        return NTASI_AGX_PACK_ERR_RANGE; /* log2 modifier, 3-bit field: cmdbuf.xml:358 */
    if ((uint32_t)in->magnify > 0x3u)      /* 2 bits, cmdbuf.xml:359 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->minify > 0x3u)       /* 2 bits, cmdbuf.xml:360 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->mip_filter > 0x3u)   /* 2 bits, cmdbuf.xml:361 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->wrap_s > 0x7u)       /* 3 bits, cmdbuf.xml:362 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->wrap_t > 0x7u)       /* 3 bits, cmdbuf.xml:363 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->wrap_r > 0x7u)       /* 3 bits, cmdbuf.xml:364 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->compare_func > 0x7u) /* 3 bits, cmdbuf.xml:366 */
        return NTASI_AGX_PACK_ERR_RANGE;
    if ((uint32_t)in->border_colour > 0x3u) /* 2 bits, cmdbuf.xml:368 */
        return NTASI_AGX_PACK_ERR_RANGE;

    field_put(&word, 0, 10, pack_lod(in->minimum_lod));
    field_put(&word, 10, 10, pack_lod(in->maximum_lod));
    field_put(&word, 20, 3, log2_u32(in->maximum_anisotropy));
    field_put(&word, 23, 2, (uint32_t)in->magnify);
    field_put(&word, 25, 2, (uint32_t)in->minify);
    field_put(&word, 27, 2, (uint32_t)in->mip_filter);
    field_put(&word, 29, 3, (uint32_t)in->wrap_s);
    field_put(&word, 32, 3, (uint32_t)in->wrap_t);
    field_put(&word, 35, 3, (uint32_t)in->wrap_r);
    field_put(&word, 38, 1, in->pixel_coordinates ? 1 : 0);
    field_put(&word, 39, 3, (uint32_t)in->compare_func);
    field_put(&word, 42, 1, in->compare_enable ? 1 : 0);
    field_put(&word, 55, 2, (uint32_t)in->border_colour);
    field_put(&word, 57, 1, in->seamful_cube_maps ? 1 : 0);

    store_le(out->opaque, NTASI_AGX_SAMPLER_LENGTH, word);
    return NTASI_AGX_PACK_OK;
}

int ntasi_agx_unpack_sampler(struct ntasi_agx_sampler *out,
                             const struct ntasi_agx_sampler_packed *in)
{
    uint64_t word;

    if (out == NULL || in == NULL)
        return NTASI_AGX_PACK_ERR_ARGUMENT;

    word = load_le(in->opaque, NTASI_AGX_SAMPLER_LENGTH);

    out->minimum_lod = unpack_lod((uint32_t)field_get(word, 0, 10));
    out->maximum_lod = unpack_lod((uint32_t)field_get(word, 10, 10));
    out->maximum_anisotropy = (uint32_t)1 << field_get(word, 20, 3);
    out->magnify = (enum ntasi_agx_filter)field_get(word, 23, 2);
    out->minify = (enum ntasi_agx_filter)field_get(word, 25, 2);
    out->mip_filter = (enum ntasi_agx_mip_filter)field_get(word, 27, 2);
    out->wrap_s = (enum ntasi_agx_wrap)field_get(word, 29, 3);
    out->wrap_t = (enum ntasi_agx_wrap)field_get(word, 32, 3);
    out->wrap_r = (enum ntasi_agx_wrap)field_get(word, 35, 3);
    out->pixel_coordinates = field_get(word, 38, 1) != 0;
    out->compare_func = (enum ntasi_agx_compare_func)field_get(word, 39, 3);
    out->compare_enable = field_get(word, 42, 1) != 0;
    out->border_colour = (enum ntasi_agx_border_colour)field_get(word, 55, 2);
    out->seamful_cube_maps = field_get(word, 57, 1) != 0;
    return NTASI_AGX_PACK_OK;
}

/* ============================================================================
 * Static assertions: every `_packed` wire struct is exactly its genxml
 * `LENGTH` in bytes (Mesa's `AGX_<NAME>_LENGTH`).
 * ========================================================================= */

_Static_assert(sizeof(struct ntasi_agx_usc_shader_packed) == 6,
               "AGX_USC_SHADER_LENGTH == 6 (cmdbuf.xml:699)");
_Static_assert(sizeof(struct ntasi_agx_cdm_launch_word_0_packed) == 4,
               "AGX_CDM_LAUNCH_WORD_0_LENGTH == 4 (cmdbuf.xml:1022)");
_Static_assert(sizeof(struct ntasi_agx_cdm_launch_word_1_packed) == 4,
               "AGX_CDM_LAUNCH_WORD_1_LENGTH == 4 (cmdbuf.xml:1031)");
_Static_assert(sizeof(struct ntasi_agx_index_list_packed) == 4,
               "AGX_INDEX_LIST_LENGTH == 4 (cmdbuf.xml:865)");
_Static_assert(sizeof(struct ntasi_agx_sampler_packed) == 8,
               "AGX_SAMPLER_LENGTH == 8 (cmdbuf.xml:355)");
