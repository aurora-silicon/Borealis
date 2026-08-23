/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_VGIC_GICV3_H
#define NTASI_VGIC_GICV3_H

/*
 * Host-testable contract seam for the GICv3 interface m1n1's vGIC emulates
 * for Windows on Apple Silicon (Apple SoCs have no physical GIC: the CPU
 * interface is hardware, but the distributor/redistributors/list-register
 * bookkeeping are all m1n1's job).
 *
 * Ported from the MIT-licensed m1n1_windows source:
 *   repos/windows-on-apple-silicon/upstream/NT-for-ASi/m1n1_windows-vgic-fixes/src/hv_vgic.h
 *   repos/windows-on-apple-silicon/upstream/NT-for-ASi/m1n1_windows-vgic-fixes/src/hv_vgic.c
 * All mask/shift constants below are copied verbatim from hv_vgic.h (prefixed
 * NTASI_ to avoid clashing with any real ARM system-register headers). The
 * pack/unpack, SGI decode, and register-offset arithmetic mirror the exact
 * expressions in hv_vgic.c's hv_vgic3_inject_irq / hv_vgic3_do_iar1 /
 * hv_vgic3_do_eoir1 / handle_vgic_dist_access, including one latent bug in
 * hv_vgic3_inject_irq (see ntasi_vgic_lr_build below) that this seam pins
 * rather than silently fixes.
 *
 * This complements ../vgic-model, which covers ICH_VTR_EL2 list-register
 * COUNT decode, ICH_ELRSR_EL2 free-LR selection, and the SGI/virq ring
 * overflow accounting (VIRQ_QUEUE_SIZE). This seam covers what vgic-model
 * does not: the bit-for-bit LR field layout, the ICC_SGI1R_EL1 decode, and
 * the distributor/redistributor banked-register offset math. Neither seam
 * duplicates the other's constants or tests.
 *
 * Pure contract: no MMIO, no UEFI, no WDK. Only stdint/stdbool/stddef.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* =======================================================================
 * ICH_LR<n>_EL2 list-register field pack/unpack
 * (hv_vgic.h ICH_LR_* ; hv_vgic.c hv_vgic3_inject_irq/do_iar1/do_eoir1)
 * ======================================================================= */

#define NTASI_ICH_LR_VIRTUAL_MASK    0xffffull
#define NTASI_ICH_LR_VIRTUAL_SHIFT   0
#define NTASI_ICH_LR_CPUID_MASK      0x7ull
#define NTASI_ICH_LR_CPUID_SHIFT     10
#define NTASI_ICH_LR_PHYSICAL_MASK   0x1fffull
#define NTASI_ICH_LR_PHYSICAL_SHIFT  32
#define NTASI_ICH_LR_STATE_MASK      0x3ull
#define NTASI_ICH_LR_STATE_SHIFT     62
#define NTASI_ICH_LR_STATE_PENDING   (1ULL << 62)
#define NTASI_ICH_LR_STATE_ACTIVE    (1ULL << 63)
#define NTASI_ICH_LR_PRIORITY_MASK   0xffull
#define NTASI_ICH_LR_PRIORITY_SHIFT  48
#define NTASI_ICH_LR_HW_MASK         0x1ull
#define NTASI_ICH_LR_HW_SHIFT        61
#define NTASI_ICH_LR_GRP_MASK        0x1ull
#define NTASI_ICH_LR_GRP_SHIFT       60
#define NTASI_ICH_LR_MAINTENANCE_IRQ (1ULL << 41)
#define NTASI_ICH_LR_GRP1            (1ULL << 60)
#define NTASI_ICH_LR_HW               (1ULL << 61)

/* Fully decoded LR, as produced by ntasi_vgic_lr_parse(). */
struct ntasi_vgic_lr {
    uint32_t vintid;         /* bits[15:0] */
    uint8_t priority;        /* bits[55:48] */
    bool active;             /* bit 63, ICH_LR_STATE_ACTIVE */
    bool pending;            /* bit 62, ICH_LR_STATE_PENDING */
    bool hw;                 /* bit 61, ICH_LR_HW */
    uint64_t hw_irq;         /* bits[44:32] (ICH_LR_PHYSICAL_MASK-wide), only
                               * meaningful when hw is true */
    bool grp1;               /* bit 60, ICH_LR_GRP1 */
    bool maintenance_irq;    /* bit 41, ICH_LR_MAINTENANCE_IRQ */
};

/*
 * Build a raw ICH_LR<n>_EL2 value EXACTLY as hv_vgic3_inject_irq does:
 *
 *   val  = (vintid & VIRTUAL_MASK) << VIRTUAL_SHIFT
 *   val |= (priority & PRIORITY_MASK) << PRIORITY_SHIFT
 *   val |= GRP1                                   // always Group 1, unconditional
 *   val |= STATE_ACTIVE  if active
 *   val |= STATE_PENDING if pending
 *   if (hw) { val |= HW; val |= hw_irq << PHYSICAL_SHIFT; }
 *   else    { val |= MAINTENANCE_IRQ; }
 *
 * GRP1 is not a parameter here because hv_vgic3_inject_irq never
 * parameterizes it either -- every injected virtual interrupt is Group 1.
 *
 * NOTE (mirrors a latent upstream bug, not fixed here): hw_irq is shifted
 * into the LR WITHOUT first being masked to ICH_LR_PHYSICAL_MASK (0x1fff,
 * 13 bits). A caller that passes an hw_irq >= 0x2000 will corrupt bits above
 * the physical field -- including, for large enough values, ICH_LR_GRP1,
 * ICH_LR_HW, ICH_LR_STATE_PENDING, or ICH_LR_STATE_ACTIVE. This function
 * reproduces that exact (unmasked) behavior so the test can pin it; see
 * test_vgic_gicv3.c's overflow test.
 */
uint64_t ntasi_vgic_lr_build(uint32_t vintid, uint8_t priority, bool active,
                              bool pending, bool hw, uint64_t hw_irq);

/*
 * Recover every field from a raw LR value. Unlike ntasi_vgic_lr_build's
 * encode side, decode DOES mask the physical field to ICH_LR_PHYSICAL_MASK
 * (this matches how the real ICH_LR<n>_EL2 register would read back: the
 * corrupted high bits landed on whatever field they aliased, not on the
 * physical field's own 13 bits).
 *
 * hw_irq and maintenance_irq are decoded mutually exclusively based on the
 * hw bit, mirroring hv_vgic3_inject_irq's if(hw)/else structure: bit 41
 * (ICH_LR_MAINTENANCE_IRQ) lies INSIDE the bit range ICH_LR_PHYSICAL_MASK/
 * SHIFT covers (bits[44:32]). That is not a collision bug -- it is how the
 * real ICH_LR_EL2 architecture works, reinterpreting the same bits depending
 * on HW -- but it means hw_irq reads back 0 when hw is false (even if raw
 * bits happen to be set there), and maintenance_irq reads back false when hw
 * is true.
 */
struct ntasi_vgic_lr ntasi_vgic_lr_parse(uint64_t lr);

/*
 * Same composition as ntasi_vgic_lr_build(), but matches the FIXED
 * hv_vgic3_inject_irq introduced by
 * integration/m1n1/0005-vgic-lr-fields-and-sgi-rs.patch (finding F1 in
 * drivers/AppleAic/README.md): hw_irq is masked to
 * ICH_LR_PHYSICAL_MASK *before* being shifted into the LR, so a hw_irq
 * outside the 13-bit physical field (>= 0x2000) aliases into range instead
 * of corrupting RES0/priority/group/HW/state bits above it. For every
 * hw_irq < 0x2000 this is bit-identical to ntasi_vgic_lr_build(); the two
 * functions diverge only in the overflow case, which is exactly the F1
 * regression this seam pins.
 */
uint64_t ntasi_vgic_lr_build_fixed(uint32_t vintid, uint8_t priority, bool active,
                                    bool pending, bool hw, uint64_t hw_irq);

/* =======================================================================
 * ICC_SGI1R_EL1 / ICH_SGI decode
 * (hv_vgic.h ICH_SGI_* ; hv_exc.c's SYSREG_ISS(ICC_SGI1R_EL1) trap handler)
 * ======================================================================= */

#define NTASI_ICH_SGI_IRQMODE_SHIFT   40
#define NTASI_ICH_SGI_IRQMODE_MASK    0x1ull
#define NTASI_ICH_SGI_TARGET_OTHERS   1ull
#define NTASI_ICH_SGI_TARGET_LIST     0ull
#define NTASI_ICH_SGI_IRQ_SHIFT       24
#define NTASI_ICH_SGI_IRQ_MASK        0xfull
#define NTASI_ICH_SGI_TARGETLIST_MASK 0xffffull
#define NTASI_ICH_SGI_RS_SHIFT        44
#define NTASI_ICH_SGI_RS_MASK         0xfull

#define NTASI_ICH_SGI_AFF1(x) (((x) >> 16) & 0xFFull)
#define NTASI_ICH_SGI_AFF2(x) (((x) >> 32) & 0xFFull)
#define NTASI_ICH_SGI_AFF3(x) (((x) >> 48) & 0xFFull)

/*
 * Decoded ICC_SGI1R_EL1 write, as extracted in hv_exc.c's SGI trap handler.
 * This is what the vGIC must translate into an Apple fast-IPI target set:
 * target_others selects "every other core" (IRM=1), otherwise the affinity
 * fields plus the 16-bit target_list select specific cores by MPIDR (IRM=0).
 *
 * NOTE (source ambiguity worth flagging, not resolved here): hv_exc.c decodes
 * `rs` (the range selector) but never applies it in the target-list matching
 * loop -- it only tests `aff0_targets & BIT(MPIDR_AFF0(mpidr))`, never
 * `BIT(MPIDR_AFF0(mpidr) - rs*16)`. Per the GICv3 spec, target_list bit N
 * means Aff0 == rs*16 + N, so on any system where RS != 0 is ever generated
 * (Aff0 > 15), upstream's matching silently targets the wrong cores. This
 * decode function returns rs verbatim; it does not attempt to apply it.
 */
struct ntasi_vgic_sgi {
    uint32_t sgi_intid;    /* bits[27:24], SGI 0-15 */
    bool target_others;    /* IRM bit 40: true = all-but-self, false = list */
    uint8_t aff1;           /* bits[23:16] */
    uint8_t aff2;           /* bits[39:32] */
    uint8_t aff3;           /* bits[55:48] */
    uint8_t rs;              /* bits[47:44], range selector (see note above) */
    uint16_t target_list;   /* bits[15:0], Aff0 bitmap relative to rs*16 */
};

struct ntasi_vgic_sgi ntasi_vgic_sgi_decode(uint64_t sgir);

/*
 * Mirrors the FIXED ICC_SGI1R_EL1 target-list matching test introduced by
 * integration/m1n1/0005-vgic-lr-fields-and-sgi-rs.patch (finding F3 in
 * drivers/AppleAic/README.md): a core with local affinity `aff0` is
 * targeted only when the range selector `rs` selects its 16-wide range
 * (aff0 >> 4 == rs) AND its bit within that range is set in `target_list`
 * (bit (aff0 & 0xf)). This replaces the pre-fix test of
 * `target_list & BIT(aff0)` alone (see the note on ntasi_vgic_sgi_decode
 * above), which ignored rs entirely. For rs == 0 and aff0 <= 15 the two
 * tests are equivalent; they diverge for rs != 0 or aff0 >= 16, which is
 * exactly what this seam pins.
 */
bool ntasi_vgic_sgi_aff0_targeted(uint8_t aff0, uint8_t rs, uint16_t target_list);

/* =======================================================================
 * GICD_* / GICR_* banked-register offset math
 * (hv_vgic.h GIC_DIST_* / GIC_REDIST_* ; hv_vgic.c handle_vgic_dist_access /
 * handle_vgic_redist_access / hv_vgic3_get_priority)
 * ======================================================================= */

enum ntasi_vgic_status {
    NTASI_VGIC_OK = 0,
    NTASI_VGIC_ERR_RANGE = -1, /* INTID out of range for this register family */
};

/* ---- Distributor offsets (GICD_*, relative to the distributor MMIO base;
 * values copied verbatim from hv_vgic.h). Only the banked/per-INTID register
 * families are modeled -- IGROUPR follows the same one-bit-per-INTID layout
 * as ISENABLER and is covered by the same ntasi_vgic_dist_bitreg() helper. */
#define NTASI_GIC_DIST_ISENABLER0    0x100u
#define NTASI_GIC_DIST_ISENABLER31   0x17Cu
#define NTASI_GIC_DIST_ICENABLER0    0x180u
#define NTASI_GIC_DIST_ICENABLER31   0x1FCu
#define NTASI_GIC_DIST_ISPENDR0      0x200u
#define NTASI_GIC_DIST_ISPENDR31     0x27Cu
#define NTASI_GIC_DIST_ICPENDR0      0x280u
#define NTASI_GIC_DIST_ICPENDR31     0x2FCu
#define NTASI_GIC_DIST_ISACTIVER0    0x300u
#define NTASI_GIC_DIST_ISACTIVER31   0x37Cu
#define NTASI_GIC_DIST_ICACTIVER0    0x380u
#define NTASI_GIC_DIST_ICACTIVER31   0x3FCu
#define NTASI_GIC_DIST_IPRIORITYR0   0x400u
#define NTASI_GIC_DIST_IPRIORITYR254 0x7F8u
#define NTASI_GIC_DIST_ICFGR0        0xC00u
#define NTASI_GIC_DIST_ICFGR63       0xCFCu

/* One bit per INTID (ISENABLER/ICENABLER/ISPENDR/ICPENDR/ISACTIVER/
 * ICACTIVER/IGROUPR families): handle_vgic_dist_access computes
 * reg_num = (relative_addr - <FAMILY>0) / 4; bit i of that 32-bit word is
 * INTID (32*reg_num + i). */
struct ntasi_vgic_bitreg {
    uint32_t byte_offset; /* MMIO byte offset of the containing 32-bit reg */
    uint32_t reg_index;   /* INTID / 32 */
    uint8_t bit;           /* INTID % 32 */
};

/* One byte per INTID (IPRIORITYR family): 255 32-bit registers, 4 INTIDs
 * (1 byte each) per register -- valid INTID range is 0..1019 (GICD_IPRIORITYR
 * only goes up to GIC_DIST_IPRIORITYR254, i.e. INTID 1020-1023 have no
 * distributor priority register and are rejected, matching the real GICv3
 * spec's reserved SPI IDs). */
struct ntasi_vgic_byte_reg {
    uint32_t byte_offset; /* exact MMIO byte offset of this INTID's byte */
    uint32_t reg_index;   /* INTID / 4 */
    uint8_t byte_in_reg;   /* INTID % 4 */
};

/* Two bits per INTID (ICFGR family): 64 32-bit registers, 16 INTIDs per
 * register. */
struct ntasi_vgic_cfgreg {
    uint32_t byte_offset; /* MMIO byte offset of the containing 32-bit reg */
    uint32_t reg_index;   /* INTID / 16 */
    uint8_t shift;          /* bit position of the 2-bit field, (INTID % 16) * 2 */
};

/*
 * base_offset must be one of the NTASI_GIC_DIST_*0 family bases above
 * (ISENABLER0, ICENABLER0, ISPENDR0, ICPENDR0, ISACTIVER0, ICACTIVER0).
 * Returns NTASI_VGIC_ERR_RANGE (without writing *out) for intid > 1023.
 */
int ntasi_vgic_dist_bitreg(uint32_t base_offset, uint32_t intid,
                           struct ntasi_vgic_bitreg *out);

/* Returns NTASI_VGIC_ERR_RANGE for intid > 1019. */
int ntasi_vgic_dist_priority(uint32_t intid, struct ntasi_vgic_byte_reg *out);

/* Returns NTASI_VGIC_ERR_RANGE for intid > 1023. */
int ntasi_vgic_dist_icfgr(uint32_t intid, struct ntasi_vgic_cfgreg *out);

/* ---- Redistributor SGI-frame offsets (GICR_*, relative to the redistributor
 * MMIO base; values copied verbatim from hv_vgic.h, which already bakes in
 * the +0x10000 SGI-frame offset from the RD frame). Each redistributor
 * covers only its own core's local INTIDs 0..31 (SGI 0-15 + PPI 16-31); a
 * single 32-bit register holds all 32 bits/INTIDs (no reg_num indexing, in
 * contrast with the distributor). */
#define NTASI_GIC_REDIST_ISENABLER0   0x10100u
#define NTASI_GIC_REDIST_ICENABLER0   0x10180u
#define NTASI_GIC_REDIST_ISPENDR0     0x10200u
#define NTASI_GIC_REDIST_ICPENDR0     0x10280u
#define NTASI_GIC_REDIST_ISACTIVER0   0x10300u
#define NTASI_GIC_REDIST_ICACTIVER0   0x10380u
#define NTASI_GIC_REDIST_IPRIORITYR0  0x10400u /* SGIs 0-15, hv_vgic3_get_priority's gicr_sgi_ipriority_reg */
#define NTASI_GIC_REDIST_IPRIORITYR4  0x10410u /* PPIs 16-31, gicr_ppi_ipriority_reg */
#define NTASI_GIC_REDIST_ICFGR0       0x10C00u /* SGIs 0-15 */
#define NTASI_GIC_REDIST_ICFGR1       0x10C04u /* PPIs 16-31 */

/*
 * base_offset must be one of the NTASI_GIC_REDIST_*0 single-register bases
 * above. Returns NTASI_VGIC_ERR_RANGE for intid > 31 (out of the local
 * SGI/PPI range a redistributor covers).
 */
int ntasi_vgic_redist_bit(uint32_t base_offset, uint32_t intid,
                          uint32_t *byte_offset, uint8_t *bit);

/*
 * Mirrors hv_vgic3_get_priority's redistributor branches exactly: intid 0-15
 * indexes gicr_sgi_ipriority_reg (base IPRIORITYR0), intid 16-31 indexes
 * gicr_ppi_ipriority_reg (base IPRIORITYR4) at (intid-16). Both branches
 * collapse to one byte-addressed offset: IPRIORITYR0 + intid.
 * Returns NTASI_VGIC_ERR_RANGE for intid > 31.
 */
int ntasi_vgic_redist_priority(uint32_t intid, uint32_t *byte_offset);

/* Returns NTASI_VGIC_ERR_RANGE for intid > 31. */
int ntasi_vgic_redist_icfgr(uint32_t intid, uint32_t *byte_offset, uint8_t *shift);

#endif
