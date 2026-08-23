/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../vgic_gicv3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

/* Pin the raw ICH_LR_* mask/shift constants against hv_vgic.h at compile
 * time, so a future edit to vgic_gicv3.h can't silently drift from the
 * upstream values it was ported from. */
_Static_assert(NTASI_ICH_LR_VIRTUAL_MASK == 0xffffull, "ICH_LR_VIRTUAL_MASK");
_Static_assert(NTASI_ICH_LR_VIRTUAL_SHIFT == 0, "ICH_LR_VIRTUAL_SHIFT");
_Static_assert(NTASI_ICH_LR_PHYSICAL_MASK == 0x1fffull, "ICH_LR_PHYSICAL_MASK");
_Static_assert(NTASI_ICH_LR_PHYSICAL_SHIFT == 32, "ICH_LR_PHYSICAL_SHIFT");
_Static_assert(NTASI_ICH_LR_PRIORITY_MASK == 0xffull, "ICH_LR_PRIORITY_MASK");
_Static_assert(NTASI_ICH_LR_PRIORITY_SHIFT == 48, "ICH_LR_PRIORITY_SHIFT");
_Static_assert(NTASI_ICH_LR_STATE_PENDING == (1ULL << 62), "ICH_LR_STATE_PENDING");
_Static_assert(NTASI_ICH_LR_STATE_ACTIVE == (1ULL << 63), "ICH_LR_STATE_ACTIVE");
_Static_assert(NTASI_ICH_LR_HW == (1ULL << 61), "ICH_LR_HW");
_Static_assert(NTASI_ICH_LR_GRP1 == (1ULL << 60), "ICH_LR_GRP1");
_Static_assert(NTASI_ICH_LR_MAINTENANCE_IRQ == (1ULL << 41), "ICH_LR_MAINTENANCE_IRQ");

_Static_assert(NTASI_ICH_SGI_IRQMODE_SHIFT == 40, "ICH_SGI_IRQMODE_SHIFT");
_Static_assert(NTASI_ICH_SGI_IRQ_SHIFT == 24, "ICH_SGI_IRQ_SHIFT");
_Static_assert(NTASI_ICH_SGI_IRQ_MASK == 0xfull, "ICH_SGI_IRQ_MASK");
_Static_assert(NTASI_ICH_SGI_RS_SHIFT == 44, "ICH_SGI_RS_SHIFT");
_Static_assert(NTASI_ICH_SGI_RS_MASK == 0xfull, "ICH_SGI_RS_MASK");
_Static_assert(NTASI_ICH_SGI_TARGETLIST_MASK == 0xffffull, "ICH_SGI_TARGETLIST_MASK");
_Static_assert(NTASI_ICH_SGI_TARGET_OTHERS == 1ull, "ICH_SGI_TARGET_OTHERS");
_Static_assert(NTASI_ICH_SGI_TARGET_LIST == 0ull, "ICH_SGI_TARGET_LIST");

/* Pin the register-family window sizes derived from the *_0/last GIC_DIST_*
 * offsets: 32 words (ISENABLER, 1 bit/INTID), 255 words (IPRIORITYR, 1
 * byte/INTID), 64 words (ICFGR, 2 bits/INTID). */
_Static_assert((NTASI_GIC_DIST_ISENABLER31 - NTASI_GIC_DIST_ISENABLER0) / 4 + 1 == 32,
               "GIC_DIST_ISENABLER word count");
_Static_assert((NTASI_GIC_DIST_IPRIORITYR254 - NTASI_GIC_DIST_IPRIORITYR0) / 4 + 1 == 255,
               "GIC_DIST_IPRIORITYR word count");
_Static_assert((NTASI_GIC_DIST_ICFGR63 - NTASI_GIC_DIST_ICFGR0) / 4 + 1 == 64,
               "GIC_DIST_ICFGR word count");

static int failures;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("vgic-gicv3-core: FAIL: %s\n", what);
        failures++;
    }
}

static void check_u64(uint64_t got, uint64_t want, const char *what)
{
    if (got != want) {
        printf("vgic-gicv3-core: FAIL: %s: got 0x%" PRIx64 " want 0x%" PRIx64 "\n",
               what, got, want);
        failures++;
    }
}

/* ===================== ICH_LR<n>_EL2 pack/unpack ===================== */

static void test_lr_maintenance_pending(void)
{
    /* Non-HW (maintenance) pending LR: vintid=33, priority=0x40,
     * active=false, pending=true, hw=false.
     *
     * hand-computed:
     *   bits[15:0]   = 33            = 0x0000000000000021
     *   bits[55:48]  = 0x40 << 48    = 0x0040000000000000
     *   bit 60 (GRP1)                = 0x1000000000000000  (always set)
     *   bit 62 (PENDING)             = 0x4000000000000000
     *   bit 41 (MAINTENANCE_IRQ)     = 0x0000020000000000  (set: hw=false)
     *   OR together                  = 0x5040020000000021
     */
    uint64_t lr = ntasi_vgic_lr_build(33, 0x40, false, true, false, 0);
    check_u64(lr, 0x5040020000000021ull, "maintenance pending LR raw value");

    struct ntasi_vgic_lr parsed = ntasi_vgic_lr_parse(lr);
    check(parsed.vintid == 33, "maintenance: vintid");
    check(parsed.priority == 0x40, "maintenance: priority");
    check(parsed.active == false, "maintenance: active");
    check(parsed.pending == true, "maintenance: pending");
    check(parsed.hw == false, "maintenance: hw");
    check(parsed.grp1 == true, "maintenance: grp1 always set");
    check(parsed.maintenance_irq == true, "maintenance: maintenance_irq bit set");
    /* bit 41 (MAINTENANCE_IRQ) sits inside the ICH_LR_PHYSICAL bit span
     * (bits[44:32]) -- decode must not let it leak into hw_irq when hw is
     * false, mirroring hv_vgic3_inject_irq's mutually exclusive if/else. */
    check(parsed.hw_irq == 0, "maintenance: hw_irq reads back 0 (not aliased with MAINTENANCE_IRQ bit)");
}

static void test_lr_hw_active(void)
{
    /* HW active LR: vintid=10, priority=0xa0, active=true, pending=false,
     * hw=true, hw_irq=0x1fff (exactly the 13-bit field's max, no overflow).
     *
     * hand-computed:
     *   bits[15:0]   = 10                     = 0x000000000000000a
     *   bits[55:48]  = 0xa0 << 48             = 0xb0a0000000000000 (combined below)
     *   bit 60 (GRP1)                          set
     *   bit 63 (ACTIVE)                        set
     *   bit 61 (HW)                            set
     *   bits[44:32]  = 0x1fff << 32           = 0x00001fff00000000
     *   OR together                            = 0xb0a01fff0000000a
     */
    uint64_t lr = ntasi_vgic_lr_build(10, 0xa0, true, false, true, 0x1fff);
    check_u64(lr, 0xb0a01fff0000000aull, "hw active LR raw value");

    struct ntasi_vgic_lr parsed = ntasi_vgic_lr_parse(lr);
    check(parsed.vintid == 10, "hw active: vintid");
    check(parsed.priority == 0xa0, "hw active: priority");
    check(parsed.active == true, "hw active: active");
    check(parsed.pending == false, "hw active: pending");
    check(parsed.hw == true, "hw active: hw");
    check(parsed.grp1 == true, "hw active: grp1 always set");
    /* hw_irq=0x1fff sets every bit in bits[44:32], including bit 41 where
     * MAINTENANCE_IRQ lives -- decode must not report maintenance_irq=true
     * just because that bit happens to be set inside the pINTID field. */
    check(parsed.maintenance_irq == false,
          "hw active: maintenance_irq NOT set when hw (not aliased with pINTID bit 9)");
    check(parsed.hw_irq == 0x1fff, "hw active: hw_irq round-trips exactly at the field's max");
}

static void test_lr_hw_irq_overflow_matches_upstream(void)
{
    /* Pin the upstream (hv_vgic3_inject_irq) behavior of NOT masking hw_irq
     * before shifting it into the LR: hw_irq = 1<<31 shifted by
     * ICH_LR_PHYSICAL_SHIFT(32) lands on bit 63 -- ICH_LR_STATE_ACTIVE --
     * even though the caller passed active=false and a hw_irq wildly outside
     * the 13-bit physical field. This is a real, reproducible latent bug in
     * the ported source; this test exists to keep this seam faithful to it
     * (not to bless it as correct behavior for new code). */
    uint64_t lr = ntasi_vgic_lr_build(5, 0x10, false, false, true, 1ull << 31);

    /* bits[15:0]=5, bits[55:48]=0x10<<48, GRP1, HW, and the corrupted
     * bit 63 from the unmasked shift: (1<<31)<<32 == 1<<63. */
    check_u64(lr, 0xb010000000000005ull, "hw_irq overflow LR raw value");
    check((lr & NTASI_ICH_LR_STATE_ACTIVE) != 0,
          "hw_irq overflow spuriously sets STATE_ACTIVE despite active=false");

    struct ntasi_vgic_lr parsed = ntasi_vgic_lr_parse(lr);
    check(parsed.active == true,
          "hw_irq overflow: parse reports active=true though build() was called with active=false");
    /* Decode masks to the 13-bit physical field, so the corrupted high bits
     * of hw_irq do not reappear in the decoded hw_irq itself. */
    check(parsed.hw_irq == 0, "hw_irq overflow: decoded hw_irq is masked to 13 bits (reads back 0)");
}

static void test_lr_vintid_masked_on_encode(void)
{
    /* vintid is masked on encode, so an out-of-range input wraps exactly
     * like hv_vgic3_inject_irq's `vintid & ICH_LR_VIRTUAL_MASK`. */
    uint64_t lr = ntasi_vgic_lr_build(0x10000 | 0x55, 0, false, false, false, 0);
    struct ntasi_vgic_lr parsed = ntasi_vgic_lr_parse(lr);
    check(parsed.vintid == 0x55, "vintid masked to 16 bits on encode");
}

/* ============== F1 fix: ntasi_vgic_lr_build_fixed() pins ============== */

static void test_lr_hw_irq_fixed_masks_to_physical_field(void)
{
    /* hw_irq=0x3FFF (>= 0x2000: bit 13 set, one bit past the 13-bit
     * physical field) -- vintid=7, priority=0x33, active=true, pending=true,
     * hw=true.
     *
     * Pre-fix (ntasi_vgic_lr_build), the unmasked shift would put bit 13 of
     * hw_irq at bit 45 of the LR (RES0). Post-fix, hw_irq is masked to
     * ICH_LR_PHYSICAL_MASK (0x1fff) first, so bits[44:32] == 0x1FFF and bit
     * 45 stays clear; priority/GRP1/state are exactly the passed-in values,
     * untouched by the overflow.
     *
     * hand-computed:
     *   bits[15:0]   = 7                          = 0x0000000000000007
     *   bits[55:48]  = 0x33 << 48                 = 0x0033000000000000
     *   bit 60 (GRP1)                               set
     *   bit 61 (HW)                                  set
     *   bit 62 (PENDING)                             set
     *   bit 63 (ACTIVE)                              set
     *   bits[44:32]  = (0x3FFF & 0x1FFF) << 32     = 0x00001FFF00000000
     *   OR together                                 = 0xF0331FFF00000007
     */
    uint64_t lr = ntasi_vgic_lr_build_fixed(7, 0x33, true, true, true, 0x3FFF);
    check_u64(lr, 0xF0331FFF00000007ull, "F1 fix: masked hw_irq overflow LR raw value");

    check((lr & (1ULL << 45)) == 0,
          "F1 fix: hw_irq bit 13 (0x3FFF's bit past the physical field) does NOT leak into bit 45");

    struct ntasi_vgic_lr parsed = ntasi_vgic_lr_parse(lr);
    check(parsed.vintid == 7, "F1 fix: vintid unaffected by hw_irq overflow");
    check(parsed.priority == 0x33, "F1 fix: priority unaffected by hw_irq overflow");
    check(parsed.grp1 == true, "F1 fix: GRP1 unaffected by hw_irq overflow");
    check(parsed.hw == true, "F1 fix: HW unaffected by hw_irq overflow");
    check(parsed.active == true, "F1 fix: STATE_ACTIVE unaffected by hw_irq overflow");
    check(parsed.pending == true, "F1 fix: STATE_PENDING unaffected by hw_irq overflow");
    check(parsed.hw_irq == 0x1FFF, "F1 fix: hw_irq masked to ICH_LR_PHYSICAL_MASK (0x1fff), not 0x3fff");
}

static void test_lr_hw_irq_fixed_no_state_corruption(void)
{
    /* Same inputs as test_lr_hw_irq_overflow_matches_upstream (the pre-fix
     * pin): vintid=5, priority=0x10, active=false, pending=false, hw=true,
     * hw_irq=1<<31. Pre-fix, the unmasked shift put bit 31 of hw_irq at bit
     * 63 of the LR -- ICH_LR_STATE_ACTIVE -- spuriously, even though the
     * caller passed active=false (raw value 0xb010000000000005). Post-fix,
     * hw_irq is masked to 13 bits before the shift; 1<<31 has none of those
     * bits set, so it contributes nothing and the LR is bit-identical to
     * hw_irq=0 (raw value 0x3010000000000005 -- leading nibble 0x3, not
     * 0xb: GRP1+HW only, no spurious ACTIVE). */
    uint64_t lr = ntasi_vgic_lr_build_fixed(5, 0x10, false, false, true, 1ull << 31);

    check_u64(lr, 0x3010000000000005ull, "F1 fix: hw_irq overflow LR raw value, no corruption");
    check((lr & NTASI_ICH_LR_STATE_ACTIVE) == 0,
          "F1 fix: hw_irq overflow no longer spuriously sets STATE_ACTIVE");

    struct ntasi_vgic_lr parsed = ntasi_vgic_lr_parse(lr);
    check(parsed.active == false,
          "F1 fix: parse reports active=false, matching what build_fixed() was called with");
    check(parsed.hw_irq == 0, "F1 fix: hw_irq masks to 0 (1<<31 has no bits inside ICH_LR_PHYSICAL_MASK)");
}

/* ===================== ICC_SGI1R_EL1 / ICH_SGI decode ================= */

static void test_sgi_target_list(void)
{
    /* sgi_intid=1, irm=TARGET_LIST(0), rs=2, aff1=0x03, aff2=0x04, aff3=0x05,
     * target_list=0x00FF.
     *
     * hand-computed:
     *   bits[15:0]   = 0x00FF                  = 0x00000000000000ff
     *   bits[27:24]  = 1 << 24                 = 0x0000000001000000
     *   bits[23:16]  = 0x03 << 16              = 0x0000000000030000
     *   bits[39:32]  = 0x04 << 32              = 0x0000000400000000
     *   bits[55:48]  = 0x05 << 48              = 0x0005000000000000
     *   bits[47:44]  = 2 << 44 (RS)            = 0x0000200000000000
     *   bit 40 (IRM=0)                          not set
     *   OR together                             = 0x00052004010300ff
     */
    uint64_t sgir = 0x00052004010300ffull;

    struct ntasi_vgic_sgi sgi = ntasi_vgic_sgi_decode(sgir);
    check(sgi.sgi_intid == 1, "target-list: sgi_intid");
    check(sgi.target_others == false, "target-list: mode is target-list");
    check(sgi.aff1 == 0x03, "target-list: aff1");
    check(sgi.aff2 == 0x04, "target-list: aff2");
    check(sgi.aff3 == 0x05, "target-list: aff3");
    check(sgi.rs == 2, "target-list: rs");
    check(sgi.target_list == 0x00FF, "target-list: target_list bitmap");
}

static void test_sgi_target_others(void)
{
    /* sgi_intid=0xf (max 4-bit SGI id), irm=TARGET_OTHERS(1), rs=0,
     * aff1=0xAA, aff2=0xBB, aff3=0xCC, target_list=0x1234 (present in the
     * raw register but ignored by target-others semantics -- decode still
     * reports it verbatim; interpreting it is the caller's job).
     *
     * hand-computed:
     *   bits[15:0]   = 0x1234
     *   bits[27:24]  = 0xf << 24
     *   bits[23:16]  = 0xAA << 16
     *   bits[39:32]  = 0xBB << 32
     *   bits[55:48]  = 0xCC << 48
     *   bits[47:44]  = 0 (RS)
     *   bit 40 (IRM=1)               = 1ULL << 40
     *   OR together                  = 0x00cc01bb0faa1234
     */
    uint64_t sgir = 0x00cc01bb0faa1234ull;

    struct ntasi_vgic_sgi sgi = ntasi_vgic_sgi_decode(sgir);
    check(sgi.sgi_intid == 0xf, "target-others: sgi_intid");
    check(sgi.target_others == true, "target-others: mode is target-others");
    check(sgi.aff1 == 0xAA, "target-others: aff1");
    check(sgi.aff2 == 0xBB, "target-others: aff2");
    check(sgi.aff3 == 0xCC, "target-others: aff3");
    check(sgi.rs == 0, "target-others: rs");
    check(sgi.target_list == 0x1234, "target-others: target_list still decoded verbatim");
}

/* ============ F3 fix: ntasi_vgic_sgi_aff0_targeted() pins ============= */

static void test_sgi_aff0_targeted_rs0(void)
{
    /* rs == 0: matching is exactly the old (pre-fix) `target_list &
     * BIT(aff0)` test, restricted to aff0 <= 15 -- the T6050 nominal case
     * (18 cores, 3 clusters of 6, Aff0 in 0..5, RSS=0 so rs is always 0). */
    check(ntasi_vgic_sgi_aff0_targeted(5, 0, 1u << 5) == true,
          "F3: rs=0, aff0=5 targeted by BIT(5) (T6050 nominal core match)");
    check(ntasi_vgic_sgi_aff0_targeted(5, 0, 1u << 4) == false,
          "F3: rs=0, aff0=5 NOT targeted when its own bit isn't set");
    check(ntasi_vgic_sgi_aff0_targeted(15, 0, 1u << 15) == true,
          "F3: rs=0, aff0=15 (top of the low range) targeted by BIT(15)");
    check(ntasi_vgic_sgi_aff0_targeted(16, 0, 0xFFFFu) == false,
          "F3: rs=0, aff0=16 NOT targeted even with every target_list bit set (aff0>>4 != rs)");
}

static void test_sgi_aff0_targeted_rs1(void)
{
    /* rs == 1: TargetList bit n now addresses Aff0 = 16 + n. This is the
     * range the pre-fix `target_list & BIT(aff0)` test could never reach
     * (aff0 >= 16 always exceeds the 16-bit target_list's own bit range). */
    check(ntasi_vgic_sgi_aff0_targeted(20, 1, 1u << 4) == true,
          "F3: rs=1, aff0=20 (0x14 = 16*1 + 4) targeted by BIT(4)");
    check(ntasi_vgic_sgi_aff0_targeted(31, 1, 1u << 15) == true,
          "F3: rs=1, aff0=31 (top of range 1) targeted by BIT(15)");

    /* The exact mis-delivery the pre-fix code produced: BIT(aff0) with
     * aff0=0 against a target_list with bit 0 set would have matched core
     * Aff0=0 for an SGI actually meant for Aff0=16 (rs=1, bit 0). Requiring
     * aff0>>4==rs correctly excludes it. */
    check(ntasi_vgic_sgi_aff0_targeted(0, 1, 1u << 0) == false,
          "F3: rs=1, aff0=0 NOT targeted by BIT(0) (that bit addresses aff0=16, not 0)");
    /* And the mirror image: a core actually in range 0 (aff0=5, one of the
     * T6050 nominal cores) must not be hit by an SGI whose rs selects
     * range 1, even though BIT(5) is set in the list. */
    check(ntasi_vgic_sgi_aff0_targeted(5, 1, 1u << 5) == false,
          "F3: rs=1, aff0=5 NOT targeted (belongs to range 0, rs selects range 1)");
}

/* ===================== Distributor register offsets =================== */

static void test_dist_intid_0(void)
{
    struct ntasi_vgic_bitreg bit;
    struct ntasi_vgic_byte_reg pri;
    struct ntasi_vgic_cfgreg cfg;

    check(ntasi_vgic_dist_bitreg(NTASI_GIC_DIST_ISENABLER0, 0, &bit) == NTASI_VGIC_OK,
          "dist intid 0: ISENABLER ok");
    check(bit.byte_offset == 0x100 && bit.reg_index == 0 && bit.bit == 0,
          "dist intid 0: ISENABLER offset/index/bit");

    check(ntasi_vgic_dist_priority(0, &pri) == NTASI_VGIC_OK, "dist intid 0: IPRIORITYR ok");
    check(pri.byte_offset == 0x400 && pri.reg_index == 0 && pri.byte_in_reg == 0,
          "dist intid 0: IPRIORITYR offset/index/byte");

    check(ntasi_vgic_dist_icfgr(0, &cfg) == NTASI_VGIC_OK, "dist intid 0: ICFGR ok");
    check(cfg.byte_offset == 0xC00 && cfg.reg_index == 0 && cfg.shift == 0,
          "dist intid 0: ICFGR offset/index/shift");
}

static void test_dist_intid_31(void)
{
    struct ntasi_vgic_bitreg bit;
    struct ntasi_vgic_byte_reg pri;
    struct ntasi_vgic_cfgreg cfg;

    /* INTID 31: last PPI. ISENABLER reg 0 (31/32=0), bit 31. */
    check(ntasi_vgic_dist_bitreg(NTASI_GIC_DIST_ISENABLER0, 31, &bit) == NTASI_VGIC_OK,
          "dist intid 31: ISENABLER ok");
    check(bit.byte_offset == 0x100 && bit.reg_index == 0 && bit.bit == 31,
          "dist intid 31: ISENABLER offset/index/bit");

    /* IPRIORITYR: reg 7 (31/4=7), byte 3 (31%4=3), byte_offset 0x400+31=0x41F. */
    check(ntasi_vgic_dist_priority(31, &pri) == NTASI_VGIC_OK, "dist intid 31: IPRIORITYR ok");
    check(pri.byte_offset == 0x41F && pri.reg_index == 7 && pri.byte_in_reg == 3,
          "dist intid 31: IPRIORITYR offset/index/byte");

    /* ICFGR: reg 1 (31/16=1), shift 30 ((31%16)*2 = 15*2), offset 0xC00+4=0xC04. */
    check(ntasi_vgic_dist_icfgr(31, &cfg) == NTASI_VGIC_OK, "dist intid 31: ICFGR ok");
    check(cfg.byte_offset == 0xC04 && cfg.reg_index == 1 && cfg.shift == 30,
          "dist intid 31: ICFGR offset/index/shift");
}

static void test_dist_intid_32(void)
{
    struct ntasi_vgic_bitreg bit;
    struct ntasi_vgic_byte_reg pri;
    struct ntasi_vgic_cfgreg cfg;

    /* INTID 32: first SPI. ISENABLER reg 1 (32/32=1), bit 0, offset 0x100+4=0x104. */
    check(ntasi_vgic_dist_bitreg(NTASI_GIC_DIST_ISENABLER0, 32, &bit) == NTASI_VGIC_OK,
          "dist intid 32: ISENABLER ok");
    check(bit.byte_offset == 0x104 && bit.reg_index == 1 && bit.bit == 0,
          "dist intid 32: ISENABLER offset/index/bit");

    /* IPRIORITYR: reg 8 (32/4=8), byte 0, offset 0x400+32=0x420. */
    check(ntasi_vgic_dist_priority(32, &pri) == NTASI_VGIC_OK, "dist intid 32: IPRIORITYR ok");
    check(pri.byte_offset == 0x420 && pri.reg_index == 8 && pri.byte_in_reg == 0,
          "dist intid 32: IPRIORITYR offset/index/byte");

    /* ICFGR: reg 2 (32/16=2), shift 0, offset 0xC00+8=0xC08. */
    check(ntasi_vgic_dist_icfgr(32, &cfg) == NTASI_VGIC_OK, "dist intid 32: ICFGR ok");
    check(cfg.byte_offset == 0xC08 && cfg.reg_index == 2 && cfg.shift == 0,
          "dist intid 32: ICFGR offset/index/shift");
}

static void test_dist_intid_1020(void)
{
    struct ntasi_vgic_bitreg bit;
    struct ntasi_vgic_byte_reg pri;
    struct ntasi_vgic_cfgreg cfg;

    /* INTID 1020 is valid for ISENABLER/ICFGR (their windows run to 1023)
     * but OUT OF RANGE for IPRIORITYR (GIC_DIST_IPRIORITYR254 only covers up
     * to INTID 1019 -- matching the real GICv3 spec's reserved SPI IDs
     * 1020-1023). This is the key boundary this seam pins. */

    /* ISENABLER: reg 31 (1020/32=31), bit 28 (1020-31*32=28),
     * offset 0x100+31*4=0x17C == GIC_DIST_ISENABLER31 exactly. */
    check(ntasi_vgic_dist_bitreg(NTASI_GIC_DIST_ISENABLER0, 1020, &bit) == NTASI_VGIC_OK,
          "dist intid 1020: ISENABLER ok");
    check(bit.byte_offset == 0x17C && bit.reg_index == 31 && bit.bit == 28,
          "dist intid 1020: ISENABLER offset/index/bit (== GIC_DIST_ISENABLER31)");
    check(bit.byte_offset == NTASI_GIC_DIST_ISENABLER31,
          "dist intid 1020: ISENABLER offset matches the header's last-register macro");

    check(ntasi_vgic_dist_priority(1020, &pri) == NTASI_VGIC_ERR_RANGE,
          "dist intid 1020: IPRIORITYR rejected (max valid INTID is 1019)");

    /* ICFGR: reg 63 (1020/16=63), shift 24 ((1020%16)*2 = 12*2),
     * offset 0xC00+63*4=0xCFC == GIC_DIST_ICFGR63 exactly. */
    check(ntasi_vgic_dist_icfgr(1020, &cfg) == NTASI_VGIC_OK, "dist intid 1020: ICFGR ok");
    check(cfg.byte_offset == 0xCFC && cfg.reg_index == 63 && cfg.shift == 24,
          "dist intid 1020: ICFGR offset/index/shift (== GIC_DIST_ICFGR63)");
    check(cfg.byte_offset == NTASI_GIC_DIST_ICFGR63,
          "dist intid 1020: ICFGR offset matches the header's last-register macro");
}

static void test_dist_priority_f2_slot(void)
{
    struct ntasi_vgic_byte_reg pri;

    /* F2 fix: ntasi_vgic_dist_priority's byte index for INTID N is
     * reg_index=N/4, byte_in_reg=N%4 -- matching the MMIO store path
     * (handle_vgic_dist_access: reg_num = (offset - GIC_DIST_IPRIORITYR0) /
     * 4, no bias). The pre-fix getter in hv_vgic.c instead computed
     * reg_index=(N-32)/4, byte_in_reg=(N-32)%4 for every SPI (N >= 32) --
     * a different slot for N=33 and N=63 below, demonstrating why the fix
     * matters (N=32 happens to coincide: (32-32)/4 == 32/4 == 8 only
     * because 32 is itself a multiple of 4; N=33 and N=63 are not). */

    /* N=32 (first SPI): reg_index=8, byte 0. */
    check(ntasi_vgic_dist_priority(32, &pri) == NTASI_VGIC_OK, "F2: intid 32 in range");
    check(pri.reg_index == 8 && pri.byte_in_reg == 0 && pri.byte_offset == 0x420,
          "F2: intid 32 -> reg_index=32/4=8, byte=32%4=0 (NOT (32-32)/4=0)");

    /* N=33: reg_index=8, byte 1. Old (N-32)/4 formula would give reg_index
     * 0 -- a different register entirely. */
    check(ntasi_vgic_dist_priority(33, &pri) == NTASI_VGIC_OK, "F2: intid 33 in range");
    check(pri.reg_index == 8 && pri.byte_in_reg == 1 && pri.byte_offset == 0x421,
          "F2: intid 33 -> reg_index=33/4=8, byte=33%4=1 (NOT (33-32)/4=0)");

    /* N=63: reg_index=15, byte 3. Old (N-32)/4 formula would give reg_index
     * 7 (31/4). */
    check(ntasi_vgic_dist_priority(63, &pri) == NTASI_VGIC_OK, "F2: intid 63 in range");
    check(pri.reg_index == 15 && pri.byte_in_reg == 3 && pri.byte_offset == 0x43F,
          "F2: intid 63 -> reg_index=63/4=15, byte=63%4=3 (NOT (63-32)/4=7)");

    /* N=1019: last INTID with a backing IPRIORITYR slot
     * (GIC_DIST_IPRIORITYR254 covers 1016..1019). reg_index=254, byte 3. */
    check(ntasi_vgic_dist_priority(1019, &pri) == NTASI_VGIC_OK, "F2: intid 1019 in range");
    check(pri.reg_index == 254 && pri.byte_in_reg == 3 && pri.byte_offset == 0x7FB,
          "F2: intid 1019 (last valid) -> reg_index=1019/4=254, byte=1019%4=3");

    /* Bounds guard: intd > 1019 must be rejected, matching the fixed
     * hv_vgic3_get_priority's `if (intd > 1019) return 0;` early-out. */
    check(ntasi_vgic_dist_priority(1020, &pri) == NTASI_VGIC_ERR_RANGE,
          "F2: intid 1020 rejected (first INTID past the bounds guard)");
    check(ntasi_vgic_dist_priority(1023, &pri) == NTASI_VGIC_ERR_RANGE,
          "F2: intid 1023 rejected (last reserved SPI ID)");
}

static void test_dist_out_of_range(void)
{
    struct ntasi_vgic_bitreg bit;
    struct ntasi_vgic_byte_reg pri;
    struct ntasi_vgic_cfgreg cfg;

    check(ntasi_vgic_dist_bitreg(NTASI_GIC_DIST_ISENABLER0, 1024, &bit) == NTASI_VGIC_ERR_RANGE,
          "dist intid 1024: ISENABLER rejected (max 1023)");
    check(ntasi_vgic_dist_priority(1024, &pri) == NTASI_VGIC_ERR_RANGE,
          "dist intid 1024: IPRIORITYR rejected");
    check(ntasi_vgic_dist_icfgr(1024, &cfg) == NTASI_VGIC_ERR_RANGE,
          "dist intid 1024: ICFGR rejected (max 1023)");

    check(ntasi_vgic_dist_bitreg(NTASI_GIC_DIST_ISENABLER0, 0, NULL) == NTASI_VGIC_ERR_RANGE,
          "dist: NULL out pointer rejected");
}

/* ===================== Redistributor register offsets ================= */

static void test_redist_offsets(void)
{
    uint32_t off;
    uint8_t bit, shift;

    /* INTID 0 (SGI 0). */
    check(ntasi_vgic_redist_bit(NTASI_GIC_REDIST_ISENABLER0, 0, &off, &bit) == NTASI_VGIC_OK,
          "redist intid 0: ISENABLER ok");
    check(off == 0x10100 && bit == 0, "redist intid 0: ISENABLER offset/bit");
    check(ntasi_vgic_redist_priority(0, &off) == NTASI_VGIC_OK, "redist intid 0: priority ok");
    check(off == 0x10400, "redist intid 0: priority offset == GIC_REDIST_IPRIORITYR0");
    check(ntasi_vgic_redist_icfgr(0, &off, &shift) == NTASI_VGIC_OK, "redist intid 0: icfgr ok");
    check(off == 0x10C00 && shift == 0, "redist intid 0: icfgr offset/shift");

    /* INTID 15 (last SGI). */
    check(ntasi_vgic_redist_bit(NTASI_GIC_REDIST_ISENABLER0, 15, &off, &bit) == NTASI_VGIC_OK,
          "redist intid 15: ISENABLER ok");
    check(off == 0x10100 && bit == 15, "redist intid 15: ISENABLER offset/bit");
    check(ntasi_vgic_redist_priority(15, &off) == NTASI_VGIC_OK, "redist intid 15: priority ok");
    check(off == 0x1040F, "redist intid 15: priority offset");
    check(ntasi_vgic_redist_icfgr(15, &off, &shift) == NTASI_VGIC_OK, "redist intid 15: icfgr ok");
    check(off == 0x10C00 && shift == 30, "redist intid 15: icfgr offset/shift (last SGI field)");

    /* INTID 16 (first PPI): priority offset must land exactly on
     * GIC_REDIST_IPRIORITYR4, the base hv_vgic3_get_priority's PPI branch
     * uses -- proof the two branches collapse to one linear byte offset. */
    check(ntasi_vgic_redist_bit(NTASI_GIC_REDIST_ISENABLER0, 16, &off, &bit) == NTASI_VGIC_OK,
          "redist intid 16: ISENABLER ok");
    check(off == 0x10100 && bit == 16, "redist intid 16: ISENABLER offset/bit");
    check(ntasi_vgic_redist_priority(16, &off) == NTASI_VGIC_OK, "redist intid 16: priority ok");
    check(off == NTASI_GIC_REDIST_IPRIORITYR4,
          "redist intid 16: priority offset == GIC_REDIST_IPRIORITYR4 (PPI branch base)");
    check(ntasi_vgic_redist_icfgr(16, &off, &shift) == NTASI_VGIC_OK, "redist intid 16: icfgr ok");
    check(off == NTASI_GIC_REDIST_ICFGR1 && shift == 0,
          "redist intid 16: icfgr offset == GIC_REDIST_ICFGR1, shift 0");

    /* INTID 31 (last PPI a redistributor covers). */
    check(ntasi_vgic_redist_bit(NTASI_GIC_REDIST_ISENABLER0, 31, &off, &bit) == NTASI_VGIC_OK,
          "redist intid 31: ISENABLER ok");
    check(off == 0x10100 && bit == 31, "redist intid 31: ISENABLER offset/bit");
    check(ntasi_vgic_redist_priority(31, &off) == NTASI_VGIC_OK, "redist intid 31: priority ok");
    check(off == 0x1041F, "redist intid 31: priority offset");
    check(ntasi_vgic_redist_icfgr(31, &off, &shift) == NTASI_VGIC_OK, "redist intid 31: icfgr ok");
    check(off == NTASI_GIC_REDIST_ICFGR1 && shift == 30, "redist intid 31: icfgr offset/shift");
}

static void test_redist_out_of_range(void)
{
    uint32_t off;
    uint8_t bit, shift;

    /* INTID 32 is an SPI: no redistributor handles it -- only the
     * distributor does. Must be rejected, not silently aliased. */
    check(ntasi_vgic_redist_bit(NTASI_GIC_REDIST_ISENABLER0, 32, &off, &bit) == NTASI_VGIC_ERR_RANGE,
          "redist intid 32: ISENABLER rejected (SPI, out of local range)");
    check(ntasi_vgic_redist_priority(32, &off) == NTASI_VGIC_ERR_RANGE,
          "redist intid 32: priority rejected");
    check(ntasi_vgic_redist_icfgr(32, &off, &shift) == NTASI_VGIC_ERR_RANGE,
          "redist intid 32: icfgr rejected");
}

int main(void)
{
    test_lr_maintenance_pending();
    test_lr_hw_active();
    test_lr_hw_irq_overflow_matches_upstream();
    test_lr_vintid_masked_on_encode();
    test_lr_hw_irq_fixed_masks_to_physical_field();
    test_lr_hw_irq_fixed_no_state_corruption();

    test_sgi_target_list();
    test_sgi_target_others();
    test_sgi_aff0_targeted_rs0();
    test_sgi_aff0_targeted_rs1();

    test_dist_intid_0();
    test_dist_intid_31();
    test_dist_intid_32();
    test_dist_intid_1020();
    test_dist_priority_f2_slot();
    test_dist_out_of_range();

    test_redist_offsets();
    test_redist_out_of_range();

    if (failures) {
        printf("vgic-gicv3-core: %d check(s) FAILED\n", failures);
        return 1;
    }

    printf("vgic-gicv3-core: LR pack/unpack, SGI decode, dist/redist offset contract passed\n");
    return 0;
}
