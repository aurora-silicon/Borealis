/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleSartCore.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-sart: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_masks(void)
{
    /* GENMASK arithmetic underlying the per-generation CONFIG fields. */
    check(NTASI_SART_GENMASK(28, 24) == 0x1f000000ull, "GENMASK(28,24)");
    check(NTASI_SART_GENMASK(18, 0) == 0x0007ffffull, "GENMASK(18,0)");
    check(NTASI_SART_GENMASK(31, 24) == 0xff000000ull, "GENMASK(31,24)");
    check(NTASI_SART_GENMASK(23, 0) == 0x00ffffffull, "GENMASK(23,0)");
    check(NTASI_SART_GENMASK(29, 0) == 0x3fffffffull, "GENMASK(29,0)");

    check(ntasi_sart_field_shift(0x1f000000u) == 24, "shift v0 flags");
    check(ntasi_sart_field_shift(0x0007ffffu) == 0, "shift v0 size");
    check(ntasi_sart_field_shift(0xff000000u) == 24, "shift v2 flags");
    check(ntasi_sart_field_shift(0x00ffffffu) == 0, "shift v2 size");
    check(ntasi_sart_field_shift(0) == 0, "shift zero mask");

    /* SARTv0 */
    check(ntasi_sart_params_v0.config_flags_mask == 0x1f000000u, "v0 FLAGS mask");
    check(ntasi_sart_params_v0.config_size_mask == 0x0007ffffu, "v0 SIZE mask");
    check(ntasi_sart_params_v0.size_max == 0x7ffffu, "v0 SIZE_MAX");
    check(ntasi_sart_params_v0.flags_allow == 0x0fu, "v0 FLAGS_ALLOW");

    /* SARTv2 */
    check(ntasi_sart_params_v2.config_flags_mask == 0xff000000u, "v2 FLAGS mask");
    check(ntasi_sart_params_v2.config_size_mask == 0x00ffffffu, "v2 SIZE mask");
    check(ntasi_sart_params_v2.size_max == 0xffffffu, "v2 SIZE_MAX");
    check(ntasi_sart_params_v2.flags_allow == 0xffu, "v2 FLAGS_ALLOW");

    /* SARTv3 */
    check(ntasi_sart_params_v3.config_flags_mask == 0u, "v3 FLAGS mask unused");
    check(ntasi_sart_params_v3.config_size_mask == 0u, "v3 SIZE mask unused");
    check(ntasi_sart_params_v3.size_max == 0x3fffffffu, "v3 SIZE_MAX");
    check(ntasi_sart_params_v3.flags_allow == 0xffu, "v3 FLAGS_ALLOW");
}

static void test_reg_offsets(void)
{
    const struct ntasi_sart_params *gens[3] = {&ntasi_sart_params_v0, &ntasi_sart_params_v2,
                                                &ntasi_sart_params_v3};
    const unsigned indices[] = {0, 1, 7, 15};

    /* CONFIG and PADDR live at the same offsets on all three generations. */
    for (unsigned g = 0; g < 3; g++) {
        for (size_t i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
            unsigned idx = indices[i];
            uint32_t off = 0xffffffffu;

            check(ntasi_sart_reg_config(gens[g], idx, &off) == NTASI_SART_OK, "reg_config ok");
            check(off == 0x00u + 4u * idx, "reg_config value");

            check(ntasi_sart_reg_paddr(gens[g], idx, &off) == NTASI_SART_OK, "reg_paddr ok");
            check(off == 0x40u + 4u * idx, "reg_paddr value");
        }
    }

    /* Only SARTv3 has a SIZE register. */
    uint32_t off = 0;
    check(ntasi_sart_reg_size(&ntasi_sart_params_v3, 0, &off) == NTASI_SART_OK, "v3 reg_size ok");
    check(off == 0x80u, "v3 reg_size(0)");
    check(ntasi_sart_reg_size(&ntasi_sart_params_v3, 15, &off) == NTASI_SART_OK,
          "v3 reg_size(15) ok");
    check(off == 0xbcu, "v3 reg_size(15)");
    check(ntasi_sart_reg_size(&ntasi_sart_params_v0, 0, &off) == NTASI_SART_ERR_ARGUMENT,
          "v0 has no SIZE register");
    check(ntasi_sart_reg_size(&ntasi_sart_params_v2, 0, &off) == NTASI_SART_ERR_ARGUMENT,
          "v2 has no SIZE register");

    /* Fixture check against sart.c's literal register map for index 15:
     * CONFIG(15)=0x3c, PADDR(15)=0x7c, SIZE(15)=0xbc. */
    check(NTASI_SART_CONFIG_OFFSET(15) == 0x3cu, "CONFIG(15) literal");
    check(NTASI_SART_PADDR_OFFSET(15) == 0x7cu, "PADDR(15) literal");
    check(NTASI_SART_SIZE_OFFSET(15) == 0xbcu, "SIZE(15) literal");
}

static void roundtrip(const struct ntasi_sart_params *p, unsigned index, uint8_t flags,
                      uint64_t paddr, uint64_t size, const char *tag)
{
    struct ntasi_sart_entry_regs regs;
    int rc = ntasi_sart_entry_encode(p, index, flags, paddr, size, &regs);
    if (rc != NTASI_SART_OK) {
        printf("apple-sart: FAIL encode %s: rc=%d\n", tag, rc);
        exit(1);
    }

    struct ntasi_sart_entry_values vals = {
        .config = regs.config.value,
        .paddr = regs.paddr.value,
        .size = regs.size.value,
    };
    uint8_t out_flags = 0;
    uint64_t out_paddr = 0, out_size = 0;
    check(ntasi_sart_entry_decode(p, &vals, &out_flags, &out_paddr, &out_size) == NTASI_SART_OK,
          "decode ok");

    if (out_flags != flags || out_paddr != paddr || out_size != size) {
        printf("apple-sart: FAIL roundtrip %s: in(flags=0x%x paddr=0x%" PRIx64 " size=0x%" PRIx64
               ") out(flags=0x%x paddr=0x%" PRIx64 " size=0x%" PRIx64 ")\n",
               tag, flags, paddr, size, out_flags, out_paddr, out_size);
        exit(1);
    }
}

static void test_roundtrip(void)
{
    /* v0/v2 use CONFIG+PADDR (2 writes); v3 also uses SIZE (3 writes). */
    struct ntasi_sart_entry_regs regs;
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0x10000000ull, 0x100000ull,
                                  &regs) == NTASI_SART_OK,
          "v0 encode for num_writes check");
    check(regs.num_writes == 2, "v0 num_writes == 2");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v2, 0, 0xff, 0x10000000ull, 0x100000ull,
                                  &regs) == NTASI_SART_OK,
          "v2 encode for num_writes check");
    check(regs.num_writes == 2, "v2 num_writes == 2");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff, 0x10000000ull, 0x100000ull,
                                  &regs) == NTASI_SART_OK,
          "v3 encode for num_writes check");
    check(regs.num_writes == 3, "v3 num_writes == 3");

    /* Several (paddr, size, flags) tuples, per generation, index 0 and 15. */
    roundtrip(&ntasi_sart_params_v0, 0, 0x0, 0x0ull, 0x0ull, "v0 zero");
    roundtrip(&ntasi_sart_params_v0, 0, 0xf, 0x00000000ull, 0x1000ull, "v0 one page");
    roundtrip(&ntasi_sart_params_v0, 15, 0xa, 0xDEAD0000ull, 0x7ffff000ull, "v0 max size idx15");
    roundtrip(&ntasi_sart_params_v0, 0, 0x0, 0x123456000ull, 0x2000ull, "v0 large paddr");

    roundtrip(&ntasi_sart_params_v2, 0, 0x0, 0x0ull, 0x0ull, "v2 zero");
    roundtrip(&ntasi_sart_params_v2, 0, 0xff, 0x40000000ull, 0x1000000ull, "v2 mid");
    roundtrip(&ntasi_sart_params_v2, 15, 0x55, 0xBEEF1000ull, 0xffffff000ull, "v2 max size idx15");

    roundtrip(&ntasi_sart_params_v3, 0, 0x0, 0x0ull, 0x0ull, "v3 zero");
    roundtrip(&ntasi_sart_params_v3, 0, 0xff, 0x100000000ull, 0x1000ull, "v3 4GiB paddr");
    roundtrip(&ntasi_sart_params_v3, 15, 0x3c, 0xC0000000ull, 0x3fffffff000ull, "v3 max size idx15");
}

static void test_generation_size_max_difference(void)
{
    /* The SAME size (in pages) is accepted or rejected depending on the
     * generation's SIZE field width:
     *   v0 SIZE_MAX  = 0x7ffff   pages (19-bit field)
     *   v2 SIZE_MAX  = 0xffffff  pages (24-bit field)
     *   v3 SIZE_MAX  = 0x3fffffff pages (30-bit field)
     */
    struct ntasi_sart_entry_regs regs;

    /* 0x80000 pages = 0x80000000 bytes: one page over v0's max, fits v2/v3. */
    uint64_t size_over_v0 = 0x80000ull << NTASI_SART_PAGE_SHIFT;
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0, size_over_v0, &regs) ==
              NTASI_SART_ERR_RANGE,
          "v0 rejects 0x80000 pages");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v2, 0, 0xff, 0, size_over_v0, &regs) ==
              NTASI_SART_OK,
          "v2 accepts 0x80000 pages");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff, 0, size_over_v0, &regs) ==
              NTASI_SART_OK,
          "v3 accepts 0x80000 pages");

    /* v0's own max is still accepted exactly at the boundary. */
    uint64_t size_v0_max = (uint64_t)ntasi_sart_params_v0.size_max << NTASI_SART_PAGE_SHIFT;
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0, size_v0_max, &regs) ==
              NTASI_SART_OK,
          "v0 accepts exactly SIZE_MAX pages");

    /* 0x1000000 pages: one page over v2's max, fits v3 but not v0. */
    uint64_t size_over_v2 = 0x1000000ull << NTASI_SART_PAGE_SHIFT;
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v2, 0, 0xff, 0, size_over_v2, &regs) ==
              NTASI_SART_ERR_RANGE,
          "v2 rejects 0x1000000 pages");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0, size_over_v2, &regs) ==
              NTASI_SART_ERR_RANGE,
          "v0 rejects 0x1000000 pages");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff, 0, size_over_v2, &regs) ==
              NTASI_SART_OK,
          "v3 accepts 0x1000000 pages");
}

static void test_over_max_rejection(void)
{
    struct ntasi_sart_entry_regs regs;

    /* v3's own SIZE_MAX boundary: max accepted, max+1 page rejected. */
    uint64_t v3_max_bytes = (uint64_t)ntasi_sart_params_v3.size_max << NTASI_SART_PAGE_SHIFT;
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff, 0, v3_max_bytes, &regs) ==
              NTASI_SART_OK,
          "v3 accepts exactly SIZE_MAX pages");
    uint64_t v3_over_bytes = v3_max_bytes + NTASI_SART_PAGE_SIZE;
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff, 0, v3_over_bytes, &regs) ==
              NTASI_SART_ERR_RANGE,
          "v3 rejects SIZE_MAX+1 pages");
}

static void test_alignment_rejection(void)
{
    struct ntasi_sart_entry_regs regs;

    /* Non-4-KiB-aligned physical address is rejected, not truncated. */
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0x1001ull, 0x1000ull, &regs) ==
              NTASI_SART_ERR_ALIGN,
          "reject unaligned paddr (+1)");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0x800ull, 0x1000ull, &regs) ==
              NTASI_SART_ERR_ALIGN,
          "reject unaligned paddr (2K aligned only)");

    /* Non-4-KiB-aligned size is rejected, not truncated. */
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0x1000ull, 0x1004ull, &regs) ==
              NTASI_SART_ERR_ALIGN,
          "reject unaligned size (+4)");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0x1000ull, 0x800ull, &regs) ==
              NTASI_SART_ERR_ALIGN,
          "reject unaligned size (2K aligned only)");

    /* Same rejections hold on v2/v3. */
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v2, 0, 0xff, 0x1001ull, 0x1000ull, &regs) ==
              NTASI_SART_ERR_ALIGN,
          "v2 reject unaligned paddr");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 0, 0xff, 0x1000ull, 0x1004ull, &regs) ==
              NTASI_SART_ERR_ALIGN,
          "v3 reject unaligned size");
}

static void test_index_rejection(void)
{
    struct ntasi_sart_entry_regs regs;
    uint32_t off = 0;

    /* index == NTASI_SART_MAX_ENTRIES (16) is out of range; 15 is the last
     * valid index. */
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 15, 0xf, 0x1000ull, 0x1000ull, &regs) ==
              NTASI_SART_OK,
          "index 15 accepted");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 16, 0xf, 0x1000ull, 0x1000ull, &regs) ==
              NTASI_SART_ERR_INDEX,
          "index 16 rejected");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v3, 100, 0xff, 0x1000ull, 0x1000ull,
                                  &regs) == NTASI_SART_ERR_INDEX,
          "index 100 rejected (v3)");

    check(ntasi_sart_reg_config(&ntasi_sart_params_v0, 16, &off) == NTASI_SART_ERR_INDEX,
          "reg_config index 16 rejected");
    check(ntasi_sart_reg_paddr(&ntasi_sart_params_v2, 16, &off) == NTASI_SART_ERR_INDEX,
          "reg_paddr index 16 rejected");
    check(ntasi_sart_reg_size(&ntasi_sart_params_v3, 16, &off) == NTASI_SART_ERR_INDEX,
          "reg_size index 16 rejected");
}

static void test_flags_rejection(void)
{
    struct ntasi_sart_entry_regs regs;

    /* SARTv0's FLAGS_ALLOW is 0xf: bit 4 and above are not allowed, even
     * though CONFIG.FLAGS is a 5-bit field that could technically hold them. */
    check(ntasi_sart_flags_allowed(&ntasi_sart_params_v0, 0x0), "v0 flags 0x0 allowed");
    check(ntasi_sart_flags_allowed(&ntasi_sart_params_v0, 0xf), "v0 flags 0xf allowed (boundary)");
    check(!ntasi_sart_flags_allowed(&ntasi_sart_params_v0, 0x10), "v0 flags 0x10 not allowed");
    check(!ntasi_sart_flags_allowed(&ntasi_sart_params_v0, 0xff), "v0 flags 0xff not allowed");

    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0x10, 0x1000ull, 0x1000ull, &regs) ==
              NTASI_SART_ERR_FLAGS,
          "v0 encode rejects flags 0x10");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xff, 0x1000ull, 0x1000ull, &regs) ==
              NTASI_SART_ERR_FLAGS,
          "v0 encode rejects flags 0xff");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0x1000ull, 0x1000ull, &regs) ==
              NTASI_SART_OK,
          "v0 encode accepts flags 0xf");

    /* SARTv2/v3's FLAGS_ALLOW is 0xff: every uint8_t value is allowed. */
    check(ntasi_sart_flags_allowed(&ntasi_sart_params_v2, 0xff), "v2 flags 0xff allowed");
    check(ntasi_sart_flags_allowed(&ntasi_sart_params_v3, 0xff), "v3 flags 0xff allowed");
    check(ntasi_sart_flags_allowed(&ntasi_sart_params_v2, 0x00), "v2 flags 0x00 allowed");
}

/*
 * Chip -> SART generation mapping, sourced authoritatively (this seam itself
 * is generation-agnostic -- callers always pass the params in, per
 * AppleSartCore.h's file header -- so this test pins the AUTHORITATIVE
 * per-chip mapping as evidence, the same role the vgic-acpi-core fixtures
 * play for chip -> GIC-base).
 *
 * m1n1's own sart.c (src/sart.c:120-137 in this workspace's checkout) reads
 * the `sart-version` ADT property purely at runtime -- it has no
 * chip_id-keyed table to cite. The authoritative, citable source instead is
 * the real Linux kernel driver's `of_device_id` table (GPL, used here only
 * as a behavioral cross-check of which generation a given SART compatible
 * string implies -- no code copied), which DOES encode this mapping:
 *
 *   drivers/soc/apple/sart.c:349-364 (Asahi Linux, apple_sart_of_match[]):
 *     "apple,t8015-sart" -> sart_ops_v0  (SARTv0)
 *     "apple,t8103-sart" -> sart_ops_v2  (SARTv2)
 *     "apple,t6000-sart" -> sart_ops_v3  (SARTv3)
 *
 * and the T600x SART's own device-tree node uses exactly that compatible
 * string, unmodified, across all three chips (Asahi Linux
 * arch/arm64/boot/dts/apple/t600x-nvme.dtsi:22-23, `DIE_NODE(sart): sart@...
 * { compatible = "apple,t6000-sart"; ... }`, included identically by
 * t6000.dtsi/t6001.dtsi/t6002.dtsi) -- so T6000 (M1 Pro), T6001 (M1 Max) and
 * T6002 (M1 Ultra) ALL use SARTv3, i.e. `ntasi_sart_params_v3` below is the
 * correct fixture for every M1 Pro/Max/Ultra SART instance. (T8103's own
 * node instead uses "apple,t8103-sart", t8103.dtsi:1502-1503, confirming
 * SARTv2 for base M1 -- consistent with the v0/v2/v3 SIZE_MAX values this
 * file already pins above.)
 */
static void test_t600x_chip_generation_mapping(void)
{
    /* T600x (M1 Pro/Max/Ultra): SARTv3. A representative ANS/NVMe DMA
     * allow-region entry, round-tripped through encode/decode exactly like
     * test_roundtrip()'s other per-generation cases. */
    roundtrip(&ntasi_sart_params_v3, 0, 0xff, 0x180000000ull, 0x2000000ull,
              "t600x (M1 Pro/Max/Ultra) SARTv3 NVMe DMA region");
    roundtrip(&ntasi_sart_params_v3, 15, 0x3c, 0x800000000ull, 0x10000000ull,
              "t600x (M1 Pro/Max/Ultra) SARTv3 idx15");

    /* Same generation struct T8112/T6020/T6021/T6022/T6030/T6031 also select
     * (all fall back to the same "apple,t6000-sart" compatible per the
     * of_device_id table cited above) -- T600x does not need its own
     * ntasi_sart_params_XXXX struct, only this pinned mapping. */
    check(ntasi_sart_params_v3.size_max == 0x3fffffffu, "t600x uses v3 SIZE_MAX (30-bit)");
    check(ntasi_sart_params_v3.flags_allow == 0xffu, "t600x uses v3 FLAGS_ALLOW (full byte)");
}

static void test_argument_guards(void)
{
    struct ntasi_sart_entry_regs regs;
    struct ntasi_sart_entry_values vals = {0, 0, 0};
    uint8_t flags = 0;
    uint64_t paddr = 0, size = 0;
    uint32_t off = 0;

    check(ntasi_sart_entry_encode(NULL, 0, 0xf, 0x1000ull, 0x1000ull, &regs) ==
              NTASI_SART_ERR_ARGUMENT,
          "encode null params");
    check(ntasi_sart_entry_encode(&ntasi_sart_params_v0, 0, 0xf, 0x1000ull, 0x1000ull, NULL) ==
              NTASI_SART_ERR_ARGUMENT,
          "encode null regs");
    check(ntasi_sart_entry_decode(NULL, &vals, &flags, &paddr, &size) == NTASI_SART_ERR_ARGUMENT,
          "decode null params");
    check(ntasi_sart_entry_decode(&ntasi_sart_params_v0, &vals, NULL, &paddr, &size) ==
              NTASI_SART_ERR_ARGUMENT,
          "decode null flags");
    check(ntasi_sart_reg_config(&ntasi_sart_params_v0, 0, NULL) == NTASI_SART_ERR_ARGUMENT,
          "reg_config null offset");
    check(!ntasi_sart_flags_allowed(NULL, 0), "flags_allowed null params");
    (void)off;
}

int main(void)
{
    test_masks();
    test_reg_offsets();
    test_roundtrip();
    test_generation_size_max_difference();
    test_over_max_rejection();
    test_alignment_rejection();
    test_index_rejection();
    test_flags_rejection();
    test_t600x_chip_generation_mapping();
    test_argument_guards();
    printf("apple-sart: register offset / encode-decode contract passed\n");
    return 0;
}
