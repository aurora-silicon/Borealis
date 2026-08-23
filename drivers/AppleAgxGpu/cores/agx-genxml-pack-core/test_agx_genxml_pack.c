/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_genxml_pack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("agx-genxml-pack: FAIL: %s\n", what);
        exit(1);
    }
}

static void check_bytes(const uint8_t *got, const uint8_t *want, size_t n, const char *what)
{
    if (memcmp(got, want, n) != 0) {
        printf("agx-genxml-pack: FAIL: %s (byte mismatch)\n", what);
        printf("  got:  ");
        for (size_t i = 0; i < n; i++)
            printf("%02x ", got[i]);
        printf("\n  want: ");
        for (size_t i = 0; i < n; i++)
            printf("%02x ", want[i]);
        printf("\n");
        exit(1);
    }
}

/* --------------------------------------------------------------------
 * 1. USC Shader golden round trip -- cmdbuf.xml:699-706
 *
 * Golden bytes derived by hand from the bit layout: Tag=0x0d (bits[7:0]),
 * loads_varyings=1 (bit8), unk_1=0 (bit9), unk_2=5 (bits[15:10]),
 * code=0x9A410100 (bits[47:16], little-endian across bytes 2..5). See
 * README.md for the full byte-by-byte derivation.
 * -------------------------------------------------------------------- */

static void test_usc_shader_golden(void)
{
    static const uint8_t golden[NTASI_AGX_USC_SHADER_LENGTH] = {
        0x0d, 0x15, 0x00, 0x01, 0x41, 0x9a,
    };
    struct ntasi_agx_usc_shader in = {
        .loads_varyings = true,
        .unk_1 = false,
        .unk_2 = 5,
        .code = 0x9A410100u,
    };
    struct ntasi_agx_usc_shader_packed packed;
    struct ntasi_agx_usc_shader out;

    check(ntasi_agx_pack_usc_shader(&packed, &in) == NTASI_AGX_PACK_OK, "pack usc_shader ok");
    check_bytes(packed.opaque, golden, sizeof(golden), "usc_shader golden bytes");

    check(ntasi_agx_unpack_usc_shader(&out, &packed) == NTASI_AGX_PACK_OK, "unpack usc_shader ok");
    check(out.loads_varyings == true, "usc_shader loads_varyings roundtrip");
    check(out.unk_1 == false, "usc_shader unk_1 roundtrip");
    check(out.unk_2 == 5, "usc_shader unk_2 roundtrip");
    check(out.code == 0x9A410100u, "usc_shader code roundtrip");

    /* Range guards. */
    in.unk_2 = 0x40; /* 6 bits max is 0x3f */
    check(ntasi_agx_pack_usc_shader(&packed, &in) == NTASI_AGX_PACK_ERR_RANGE,
          "usc_shader rejects unk_2 overflow");
    in.unk_2 = 0;
    in.code = 0x100000000ull;
    check(ntasi_agx_pack_usc_shader(&packed, &in) == NTASI_AGX_PACK_ERR_RANGE,
          "usc_shader rejects code >= 2^32");

    check(ntasi_agx_pack_usc_shader(NULL, &in) == NTASI_AGX_PACK_ERR_ARGUMENT,
          "usc_shader pack null out");
    check(ntasi_agx_unpack_usc_shader(&out, NULL) == NTASI_AGX_PACK_ERR_ARGUMENT,
          "usc_shader unpack null in");

    /* Tag mismatch: corrupt byte 0 (the forced USC Control tag) and confirm
     * unpack fails closed instead of silently accepting garbage. */
    packed.opaque[0] = 0x1d; /* "Uniform" tag, not "Shader" */
    check(ntasi_agx_unpack_usc_shader(&out, &packed) == NTASI_AGX_PACK_ERR_TAG,
          "usc_shader unpack detects wrong tag");
}

/* --------------------------------------------------------------------
 * 2/3. CDM Launch Word 0/1 golden round trip -- cmdbuf.xml:1022-1033
 * -------------------------------------------------------------------- */

static void test_cdm_launch_golden(void)
{
    static const uint8_t golden0[NTASI_AGX_CDM_LAUNCH_WORD_0_LENGTH] = {
        0x18, 0x12, 0x00, 0x00,
    };
    struct ntasi_agx_cdm_launch_word_0 in0 = {
        .uniform_register_count = 256,        /* groups(64) -> encodes to 4 */
        .texture_state_register_count = 8,     /* groups(8)  -> encodes to 1 */
        .sampler_state_register_count = NTASI_AGX_SAMPLER_STATES_4_COMPACT,
        .preshader_register_count = 16,        /* groups(16) -> encodes to 1 */
        .mode = NTASI_AGX_CDM_MODE_DIRECT,
    };
    struct ntasi_agx_cdm_launch_word_0_packed packed0;
    struct ntasi_agx_cdm_launch_word_0 out0;

    check(ntasi_agx_pack_cdm_launch_word_0(&packed0, &in0) == NTASI_AGX_PACK_OK,
          "pack cdm_launch_word_0 ok");
    check_bytes(packed0.opaque, golden0, sizeof(golden0), "cdm_launch_word_0 golden bytes");

    check(ntasi_agx_unpack_cdm_launch_word_0(&out0, &packed0) == NTASI_AGX_PACK_OK,
          "unpack cdm_launch_word_0 ok");
    check(out0.uniform_register_count == 256, "cdm_launch_word_0 uniform roundtrip");
    check(out0.texture_state_register_count == 8, "cdm_launch_word_0 texture roundtrip");
    check(out0.sampler_state_register_count == NTASI_AGX_SAMPLER_STATES_4_COMPACT,
          "cdm_launch_word_0 sampler roundtrip");
    check(out0.preshader_register_count == 16, "cdm_launch_word_0 preshader roundtrip");
    check(out0.mode == NTASI_AGX_CDM_MODE_DIRECT, "cdm_launch_word_0 mode roundtrip");

    /* groups() encoding edge cases (agx_pack_header.h:64-82):
     *   - 0 is not representable -> clamps to the minimum (1 group).
     *   - the group count equal to 2^length ("all groups") encodes as 0. */
    in0.uniform_register_count = 0;
    check(ntasi_agx_pack_cdm_launch_word_0(&packed0, &in0) == NTASI_AGX_PACK_OK,
          "cdm_launch_word_0 zero uniform count clamps to 1 group, not an error");
    check(ntasi_agx_unpack_cdm_launch_word_0(&out0, &packed0) == NTASI_AGX_PACK_OK, "unpack ok");
    check(out0.uniform_register_count == 64,
          "cdm_launch_word_0 zero-in decodes to one group (64) -- matches Mesa exactly, "
          "not a bijective encoding");

    in0.uniform_register_count = 512; /* ceil(512/64) == 8 == 2^3 -> "all" encoding (raw 0) */
    check(ntasi_agx_pack_cdm_launch_word_0(&packed0, &in0) == NTASI_AGX_PACK_OK,
          "cdm_launch_word_0 512 hits the all-groups (0) encoding");
    check(ntasi_agx_unpack_cdm_launch_word_0(&out0, &packed0) == NTASI_AGX_PACK_OK, "unpack ok");
    check(out0.uniform_register_count == 512, "cdm_launch_word_0 512 roundtrips exactly");

    in0.uniform_register_count = 576; /* ceil(576/64) == 9 > 2^3 -- not representable */
    check(ntasi_agx_pack_cdm_launch_word_0(&packed0, &in0) == NTASI_AGX_PACK_ERR_RANGE,
          "cdm_launch_word_0 rejects an unrepresentable group count");

    check(ntasi_agx_pack_cdm_launch_word_0(NULL, &in0) == NTASI_AGX_PACK_ERR_ARGUMENT,
          "cdm_launch_word_0 pack null out");

    /* Tag mismatch: block type forced to Launch(0); flip it via the packed
     * bytes directly (bits [31:29] -> top 3 bits of byte 3). */
    in0.uniform_register_count = 256;
    check(ntasi_agx_pack_cdm_launch_word_0(&packed0, &in0) == NTASI_AGX_PACK_OK, "repack ok");
    packed0.opaque[3] |= 0x60; /* forces block type to nonzero */
    check(ntasi_agx_unpack_cdm_launch_word_0(&out0, &packed0) == NTASI_AGX_PACK_ERR_TAG,
          "cdm_launch_word_0 unpack detects wrong block type");

    /* --- CDM Launch Word 1: pipeline address, modifier shr(6) --- */
    static const uint8_t golden1[NTASI_AGX_CDM_LAUNCH_WORD_1_LENGTH] = {
        0x40, 0x80, 0x23, 0x01,
    };
    struct ntasi_agx_cdm_launch_word_1 in1 = {.pipeline = 0x01238040u};
    struct ntasi_agx_cdm_launch_word_1_packed packed1;
    struct ntasi_agx_cdm_launch_word_1 out1;

    check(ntasi_agx_pack_cdm_launch_word_1(&packed1, &in1) == NTASI_AGX_PACK_OK,
          "pack cdm_launch_word_1 ok");
    check_bytes(packed1.opaque, golden1, sizeof(golden1), "cdm_launch_word_1 golden bytes");

    check(ntasi_agx_unpack_cdm_launch_word_1(&out1, &packed1) == NTASI_AGX_PACK_OK,
          "unpack cdm_launch_word_1 ok");
    check(out1.pipeline == 0x01238040u, "cdm_launch_word_1 pipeline roundtrip");

    in1.pipeline = 0x01238041u; /* not 64-byte aligned */
    check(ntasi_agx_pack_cdm_launch_word_1(&packed1, &in1) == NTASI_AGX_PACK_ERR_RANGE,
          "cdm_launch_word_1 rejects misaligned pipeline");

    in1.pipeline = 0x100000000ull; /* >= 2^32, exceeds Mesa's own bound */
    check(ntasi_agx_pack_cdm_launch_word_1(&packed1, &in1) == NTASI_AGX_PACK_ERR_RANGE,
          "cdm_launch_word_1 rejects pipeline >= 2^32");
}

/* --------------------------------------------------------------------
 * 4. Index List golden round trip -- cmdbuf.xml:865-885
 *
 * Models a direct (non-indexed-buffer-absent) triangle draw with U16
 * indices: index buffer, count, instance count and start all present.
 * -------------------------------------------------------------------- */

static void test_index_list_golden(void)
{
    static const uint8_t golden[NTASI_AGX_INDEX_LIST_LENGTH] = {
        0x00, 0x06, 0xf2, 0x61,
    };
    struct ntasi_agx_index_list in = {
        .index_buffer_hi = 0x00,
        .primitive = NTASI_AGX_PRIMITIVE_TRIANGLES,
        .restart_enable = false,
        .index_size = NTASI_AGX_INDEX_SIZE_U16,
        .index_buffer_size_present = true,
        .index_buffer_present = true,
        .index_count_present = true,
        .instance_count_present = true,
        .start_present = true,
        .unk_1_present = false,
        .indirect_buffer_present = false,
        .unk_2_present = false,
    };
    struct ntasi_agx_index_list_packed packed;
    struct ntasi_agx_index_list out;

    check(ntasi_agx_pack_index_list(&packed, &in) == NTASI_AGX_PACK_OK, "pack index_list ok");
    check_bytes(packed.opaque, golden, sizeof(golden), "index_list golden bytes");

    check(ntasi_agx_unpack_index_list(&out, &packed) == NTASI_AGX_PACK_OK, "unpack index_list ok");
    check(out.primitive == NTASI_AGX_PRIMITIVE_TRIANGLES, "index_list primitive roundtrip");
    check(out.index_size == NTASI_AGX_INDEX_SIZE_U16, "index_list index_size roundtrip");
    check(out.restart_enable == false, "index_list restart_enable roundtrip");
    check(out.index_buffer_size_present == true, "index_list ibsize_present roundtrip");
    check(out.index_buffer_present == true, "index_list ib_present roundtrip");
    check(out.index_count_present == true, "index_list icount_present roundtrip");
    check(out.instance_count_present == true, "index_list instcount_present roundtrip");
    check(out.start_present == true, "index_list start_present roundtrip");
    check(out.unk_1_present == false, "index_list unk_1_present roundtrip");
    check(out.indirect_buffer_present == false, "index_list indirect_present roundtrip");
    check(out.unk_2_present == false, "index_list unk_2_present roundtrip");

    /* A second vector: restart-enabled U32 indexed draw with an indirect
     * buffer (no direct count/start words). */
    struct ntasi_agx_index_list in2 = {
        .index_buffer_hi = 0x7f,
        .primitive = NTASI_AGX_PRIMITIVE_TRIANGLE_STRIP,
        .restart_enable = true,
        .index_size = NTASI_AGX_INDEX_SIZE_U32,
        .index_buffer_size_present = false,
        .index_buffer_present = false,
        .index_count_present = false,
        .instance_count_present = false,
        .start_present = false,
        .unk_1_present = false,
        .indirect_buffer_present = true,
        .unk_2_present = false,
    };
    check(ntasi_agx_pack_index_list(&packed, &in2) == NTASI_AGX_PACK_OK, "pack index_list 2 ok");
    check(ntasi_agx_unpack_index_list(&out, &packed) == NTASI_AGX_PACK_OK, "unpack index_list 2 ok");
    check(out.index_buffer_hi == 0x7f, "index_list 2 buffer_hi roundtrip");
    check(out.primitive == NTASI_AGX_PRIMITIVE_TRIANGLE_STRIP, "index_list 2 primitive roundtrip");
    check(out.restart_enable == true, "index_list 2 restart roundtrip");
    check(out.index_size == NTASI_AGX_INDEX_SIZE_U32, "index_list 2 index_size roundtrip");
    check(out.indirect_buffer_present == true, "index_list 2 indirect roundtrip");

    /* Range guards: primitive/index_size widths (Index List packs the raw
     * enum ordinal directly, so any value that does not fit the field width
     * is rejected, matching Mesa's own bounds-only validation). */
    in.primitive = (enum ntasi_agx_primitive)300; /* exceeds the 8-bit field */
    check(ntasi_agx_pack_index_list(&packed, &in) == NTASI_AGX_PACK_ERR_RANGE,
          "index_list rejects primitive overflow");
    in.primitive = NTASI_AGX_PRIMITIVE_TRIANGLES;
    in.index_size = (enum ntasi_agx_index_size)9; /* exceeds the 3-bit field */
    check(ntasi_agx_pack_index_list(&packed, &in) == NTASI_AGX_PACK_ERR_RANGE,
          "index_list rejects index_size overflow");

    check(ntasi_agx_pack_index_list(NULL, &in) == NTASI_AGX_PACK_ERR_ARGUMENT,
          "index_list pack null out");

    /* Tag mismatch: corrupt the forced Block Type (bits[31:29]). */
    in.index_size = NTASI_AGX_INDEX_SIZE_U16;
    check(ntasi_agx_pack_index_list(&packed, &in) == NTASI_AGX_PACK_OK, "repack ok");
    packed.opaque[3] &= ~0xe0u; /* clears block type to 0 (PPP State Update) */
    check(ntasi_agx_unpack_index_list(&out, &packed) == NTASI_AGX_PACK_ERR_TAG,
          "index_list unpack detects wrong block type");
}

/* --------------------------------------------------------------------
 * 5. Sampler golden round trip -- cmdbuf.xml:355-370
 * -------------------------------------------------------------------- */

static void test_sampler_golden(void)
{
    static const uint8_t golden[NTASI_AGX_SAMPLER_LENGTH] = {
        0x00, 0x80, 0xac, 0x32, 0x01, 0x00, 0x00, 0x00,
    };
    struct ntasi_agx_sampler in = {
        .minimum_lod = 0.0f,
        .maximum_lod = 12.5f,
        .maximum_anisotropy = 4,
        .magnify = NTASI_AGX_FILTER_LINEAR,
        .minify = NTASI_AGX_FILTER_LINEAR,
        .mip_filter = NTASI_AGX_MIP_FILTER_LINEAR,
        .wrap_s = NTASI_AGX_WRAP_REPEAT,
        .wrap_t = NTASI_AGX_WRAP_REPEAT,
        .wrap_r = NTASI_AGX_WRAP_CLAMP_TO_EDGE,
        .pixel_coordinates = false,
        .compare_func = NTASI_AGX_COMPARE_FUNC_LEQUAL,
        .compare_enable = false,
        .border_colour = NTASI_AGX_BORDER_COLOUR_TRANSPARENT_BLACK,
        .seamful_cube_maps = false,
    };
    struct ntasi_agx_sampler_packed packed;
    struct ntasi_agx_sampler out;

    check(ntasi_agx_pack_sampler(&packed, &in) == NTASI_AGX_PACK_OK, "pack sampler ok");
    check_bytes(packed.opaque, golden, sizeof(golden), "sampler golden bytes");

    check(ntasi_agx_unpack_sampler(&out, &packed) == NTASI_AGX_PACK_OK, "unpack sampler ok");
    check(out.minimum_lod == 0.0f, "sampler minimum_lod roundtrip");
    check(out.maximum_lod == 12.5f, "sampler maximum_lod roundtrip");
    check(out.maximum_anisotropy == 4, "sampler anisotropy roundtrip");
    check(out.magnify == NTASI_AGX_FILTER_LINEAR, "sampler magnify roundtrip");
    check(out.minify == NTASI_AGX_FILTER_LINEAR, "sampler minify roundtrip");
    check(out.mip_filter == NTASI_AGX_MIP_FILTER_LINEAR, "sampler mip_filter roundtrip");
    check(out.wrap_s == NTASI_AGX_WRAP_REPEAT, "sampler wrap_s roundtrip");
    check(out.wrap_t == NTASI_AGX_WRAP_REPEAT, "sampler wrap_t roundtrip");
    check(out.wrap_r == NTASI_AGX_WRAP_CLAMP_TO_EDGE, "sampler wrap_r roundtrip");
    check(out.compare_func == NTASI_AGX_COMPARE_FUNC_LEQUAL, "sampler compare_func roundtrip");
    check(out.border_colour == NTASI_AGX_BORDER_COLOUR_TRANSPARENT_BLACK,
          "sampler border_colour roundtrip");

    /* LOD is 4:6 fixed point clamped to [0.0, 14.0] (agx_pack_header.h:43-49)
     * -- out-of-range inputs clamp rather than erroring, exactly like Mesa's
     * generated __gen_pack_lod. */
    in.minimum_lod = -5.0f;
    in.maximum_lod = 999.0f;
    check(ntasi_agx_pack_sampler(&packed, &in) == NTASI_AGX_PACK_OK, "sampler lod clamp pack ok");
    check(ntasi_agx_unpack_sampler(&out, &packed) == NTASI_AGX_PACK_OK, "sampler lod clamp unpack ok");
    check(out.minimum_lod == 0.0f, "sampler minimum_lod clamps to 0.0");
    check(out.maximum_lod == 14.0f, "sampler maximum_lod clamps to 14.0");
    in.minimum_lod = 0.0f;
    in.maximum_lod = 12.5f;

    /* log2 modifier: anisotropy must be a nonzero power of two, 1..128
     * (3-bit field). */
    in.maximum_anisotropy = 3; /* not a power of two */
    check(ntasi_agx_pack_sampler(&packed, &in) == NTASI_AGX_PACK_ERR_RANGE,
          "sampler rejects non-power-of-two anisotropy");
    in.maximum_anisotropy = 256; /* power of two but log2()==8 overflows 3 bits */
    check(ntasi_agx_pack_sampler(&packed, &in) == NTASI_AGX_PACK_ERR_RANGE,
          "sampler rejects anisotropy exceeding the 3-bit field");
    in.maximum_anisotropy = 128; /* max representable: log2==7 */
    check(ntasi_agx_pack_sampler(&packed, &in) == NTASI_AGX_PACK_OK,
          "sampler accepts max representable anisotropy (128)");
    check(ntasi_agx_unpack_sampler(&out, &packed) == NTASI_AGX_PACK_OK, "unpack ok");
    check(out.maximum_anisotropy == 128, "sampler anisotropy 128 roundtrip");
    in.maximum_anisotropy = 4;

    /* Enum field-width guards. */
    in.wrap_s = (enum ntasi_agx_wrap)9; /* exceeds the 3-bit field */
    check(ntasi_agx_pack_sampler(&packed, &in) == NTASI_AGX_PACK_ERR_RANGE,
          "sampler rejects wrap_s overflow");
    in.wrap_s = NTASI_AGX_WRAP_REPEAT;

    check(ntasi_agx_pack_sampler(NULL, &in) == NTASI_AGX_PACK_ERR_ARGUMENT,
          "sampler pack null out");
    check(ntasi_agx_unpack_sampler(&out, NULL) == NTASI_AGX_PACK_ERR_ARGUMENT,
          "sampler unpack null in");
}

int main(void)
{
    test_usc_shader_golden();
    test_cdm_launch_golden();
    test_index_list_golden();
    test_sampler_golden();
    printf("agx-genxml-pack: USC Shader / CDM Launch Word 0+1 / Index List / Sampler "
           "genxml pack/unpack contract passed\n");
    return 0;
}
