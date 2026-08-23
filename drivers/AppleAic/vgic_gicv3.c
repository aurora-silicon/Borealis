/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "vgic_gicv3.h"

/* ---- ICH_LR<n>_EL2 -------------------------------------------------- */

uint64_t ntasi_vgic_lr_build(uint32_t vintid, uint8_t priority, bool active,
                              bool pending, bool hw, uint64_t hw_irq)
{
    uint64_t val = 0;

    val |= ((uint64_t)vintid & NTASI_ICH_LR_VIRTUAL_MASK) << NTASI_ICH_LR_VIRTUAL_SHIFT;
    val |= ((uint64_t)priority & NTASI_ICH_LR_PRIORITY_MASK) << NTASI_ICH_LR_PRIORITY_SHIFT;
    val |= NTASI_ICH_LR_GRP1;

    if (active)
        val |= NTASI_ICH_LR_STATE_ACTIVE;
    if (pending)
        val |= NTASI_ICH_LR_STATE_PENDING;
    if (hw) {
        val |= NTASI_ICH_LR_HW;
        /* Deliberately NOT masked with NTASI_ICH_LR_PHYSICAL_MASK first --
         * mirrors hv_vgic3_inject_irq's `val |= hw_irq << ICH_LR_PHYSICAL_SHIFT;`
         * exactly, overflow and all. See the header comment. */
        val |= hw_irq << NTASI_ICH_LR_PHYSICAL_SHIFT;
    } else {
        val |= NTASI_ICH_LR_MAINTENANCE_IRQ;
    }

    return val;
}

uint64_t ntasi_vgic_lr_build_fixed(uint32_t vintid, uint8_t priority, bool active,
                                    bool pending, bool hw, uint64_t hw_irq)
{
    uint64_t val = 0;

    val |= ((uint64_t)vintid & NTASI_ICH_LR_VIRTUAL_MASK) << NTASI_ICH_LR_VIRTUAL_SHIFT;
    val |= ((uint64_t)priority & NTASI_ICH_LR_PRIORITY_MASK) << NTASI_ICH_LR_PRIORITY_SHIFT;
    val |= NTASI_ICH_LR_GRP1;

    if (active)
        val |= NTASI_ICH_LR_STATE_ACTIVE;
    if (pending)
        val |= NTASI_ICH_LR_STATE_PENDING;
    if (hw) {
        val |= NTASI_ICH_LR_HW;
        /* F1 fix: mask to the 13-bit physical field before shifting, unlike
         * ntasi_vgic_lr_build()'s deliberate reproduction of the unmasked
         * upstream shift. */
        val |= (hw_irq & NTASI_ICH_LR_PHYSICAL_MASK) << NTASI_ICH_LR_PHYSICAL_SHIFT;
    } else {
        val |= NTASI_ICH_LR_MAINTENANCE_IRQ;
    }

    return val;
}

struct ntasi_vgic_lr ntasi_vgic_lr_parse(uint64_t lr)
{
    struct ntasi_vgic_lr out;

    out.vintid = (uint32_t)((lr >> NTASI_ICH_LR_VIRTUAL_SHIFT) & NTASI_ICH_LR_VIRTUAL_MASK);
    out.priority = (uint8_t)((lr >> NTASI_ICH_LR_PRIORITY_SHIFT) & NTASI_ICH_LR_PRIORITY_MASK);
    out.active = (lr & NTASI_ICH_LR_STATE_ACTIVE) != 0;
    out.pending = (lr & NTASI_ICH_LR_STATE_PENDING) != 0;
    out.hw = (lr & NTASI_ICH_LR_HW) != 0;
    out.grp1 = (lr & NTASI_ICH_LR_GRP1) != 0;

    /* ICH_LR_MAINTENANCE_IRQ (bit 41) lies INSIDE the bit range
     * ICH_LR_PHYSICAL_MASK/SHIFT covers (bits [44:32]): this is not a
     * collision bug, it is how the real ICH_LR_EL2 architecture works -- the
     * same bits are reinterpreted depending on HW, exactly mirroring the
     * mutually exclusive if(hw)/else branches in hv_vgic3_inject_irq. So the
     * two fields must be decoded mutually exclusively too, or a HW LR's
     * pINTID bits would spuriously appear to set the maintenance flag (and
     * vice versa for a maintenance LR whose EOI bit lands inside the pINTID
     * field's span). */
    if (out.hw) {
        out.hw_irq = (lr >> NTASI_ICH_LR_PHYSICAL_SHIFT) & NTASI_ICH_LR_PHYSICAL_MASK;
        out.maintenance_irq = false;
    } else {
        out.hw_irq = 0;
        out.maintenance_irq = (lr & NTASI_ICH_LR_MAINTENANCE_IRQ) != 0;
    }

    return out;
}

/* ---- ICC_SGI1R_EL1 / ICH_SGI ----------------------------------------- */

struct ntasi_vgic_sgi ntasi_vgic_sgi_decode(uint64_t sgir)
{
    struct ntasi_vgic_sgi out;
    uint64_t irm;

    out.sgi_intid = (uint32_t)((sgir >> NTASI_ICH_SGI_IRQ_SHIFT) & NTASI_ICH_SGI_IRQ_MASK);
    irm = (sgir >> NTASI_ICH_SGI_IRQMODE_SHIFT) & NTASI_ICH_SGI_IRQMODE_MASK;
    out.target_others = (irm == NTASI_ICH_SGI_TARGET_OTHERS);
    out.aff1 = (uint8_t)NTASI_ICH_SGI_AFF1(sgir);
    out.aff2 = (uint8_t)NTASI_ICH_SGI_AFF2(sgir);
    out.aff3 = (uint8_t)NTASI_ICH_SGI_AFF3(sgir);
    out.rs = (uint8_t)((sgir >> NTASI_ICH_SGI_RS_SHIFT) & NTASI_ICH_SGI_RS_MASK);
    out.target_list = (uint16_t)(sgir & NTASI_ICH_SGI_TARGETLIST_MASK);

    return out;
}

bool ntasi_vgic_sgi_aff0_targeted(uint8_t aff0, uint8_t rs, uint16_t target_list)
{
    /* F3 fix: TargetList bit n addresses the PE with Aff0 = rs*16 + n, so a
     * core only matches when rs selects its 16-wide range... */
    if ((uint8_t)(aff0 >> 4) != rs)
        return false;
    /* ...and its bit within that range is set. */
    return (target_list & (uint16_t)(1u << (aff0 & 0xfu))) != 0;
}

/* ---- Distributor register offsets ------------------------------------ */

/* Number of 32-bit registers in each family, derived from the *_0 / last
 * offset macros exactly as hv_vgic.h defines the family's MMIO window. */
#define NTASI_DIST_BITREG_WORDS \
    (((NTASI_GIC_DIST_ISENABLER31 - NTASI_GIC_DIST_ISENABLER0) / 4u) + 1u)
#define NTASI_DIST_PRIORITY_WORDS \
    (((NTASI_GIC_DIST_IPRIORITYR254 - NTASI_GIC_DIST_IPRIORITYR0) / 4u) + 1u)
#define NTASI_DIST_ICFGR_WORDS \
    (((NTASI_GIC_DIST_ICFGR63 - NTASI_GIC_DIST_ICFGR0) / 4u) + 1u)

#define NTASI_DIST_BITREG_MAX_INTID (NTASI_DIST_BITREG_WORDS * 32u - 1u)
#define NTASI_DIST_PRIORITY_MAX_INTID (NTASI_DIST_PRIORITY_WORDS * 4u - 1u)
#define NTASI_DIST_ICFGR_MAX_INTID (NTASI_DIST_ICFGR_WORDS * 16u - 1u)

int ntasi_vgic_dist_bitreg(uint32_t base_offset, uint32_t intid,
                           struct ntasi_vgic_bitreg *out)
{
    if (out == NULL)
        return NTASI_VGIC_ERR_RANGE;
    if (intid > NTASI_DIST_BITREG_MAX_INTID)
        return NTASI_VGIC_ERR_RANGE;

    out->reg_index = intid / 32u;
    out->bit = (uint8_t)(intid % 32u);
    out->byte_offset = base_offset + out->reg_index * 4u;

    return NTASI_VGIC_OK;
}

int ntasi_vgic_dist_priority(uint32_t intid, struct ntasi_vgic_byte_reg *out)
{
    if (out == NULL)
        return NTASI_VGIC_ERR_RANGE;
    if (intid > NTASI_DIST_PRIORITY_MAX_INTID)
        return NTASI_VGIC_ERR_RANGE;

    out->reg_index = intid / 4u;
    out->byte_in_reg = (uint8_t)(intid % 4u);
    out->byte_offset = NTASI_GIC_DIST_IPRIORITYR0 + intid;

    return NTASI_VGIC_OK;
}

int ntasi_vgic_dist_icfgr(uint32_t intid, struct ntasi_vgic_cfgreg *out)
{
    if (out == NULL)
        return NTASI_VGIC_ERR_RANGE;
    if (intid > NTASI_DIST_ICFGR_MAX_INTID)
        return NTASI_VGIC_ERR_RANGE;

    out->reg_index = intid / 16u;
    out->shift = (uint8_t)((intid % 16u) * 2u);
    out->byte_offset = NTASI_GIC_DIST_ICFGR0 + out->reg_index * 4u;

    return NTASI_VGIC_OK;
}

/* ---- Redistributor SGI-frame register offsets ------------------------ */

/* A redistributor's SGI frame only ever covers local INTIDs 0..31. */
#define NTASI_REDIST_MAX_INTID 31u

int ntasi_vgic_redist_bit(uint32_t base_offset, uint32_t intid,
                          uint32_t *byte_offset, uint8_t *bit)
{
    if (byte_offset == NULL || bit == NULL)
        return NTASI_VGIC_ERR_RANGE;
    if (intid > NTASI_REDIST_MAX_INTID)
        return NTASI_VGIC_ERR_RANGE;

    /* Unlike the distributor, the whole local INTID range lives in a single
     * 32-bit register -- no reg_num multiplication. */
    *byte_offset = base_offset;
    *bit = (uint8_t)intid;

    return NTASI_VGIC_OK;
}

int ntasi_vgic_redist_priority(uint32_t intid, uint32_t *byte_offset)
{
    if (byte_offset == NULL)
        return NTASI_VGIC_ERR_RANGE;
    if (intid > NTASI_REDIST_MAX_INTID)
        return NTASI_VGIC_ERR_RANGE;

    /* hv_vgic3_get_priority splits this into two branches (SGI 0-15 against
     * gicr_sgi_ipriority_reg, PPI 16-31 against gicr_ppi_ipriority_reg at
     * offset intid-16) that are byte-adjacent in the real register file, so
     * they collapse to one linear offset: IPRIORITYR0 + intid. */
    *byte_offset = NTASI_GIC_REDIST_IPRIORITYR0 + intid;

    return NTASI_VGIC_OK;
}

int ntasi_vgic_redist_icfgr(uint32_t intid, uint32_t *byte_offset, uint8_t *shift)
{
    if (byte_offset == NULL || shift == NULL)
        return NTASI_VGIC_ERR_RANGE;
    if (intid > NTASI_REDIST_MAX_INTID)
        return NTASI_VGIC_ERR_RANGE;

    /* ICFGR0 covers SGIs 0-15, ICFGR1 covers PPIs 16-31: 16 INTIDs/register,
     * 2 bits each, same as the distributor's ICFGR family. */
    *byte_offset = (intid < 16u) ? NTASI_GIC_REDIST_ICFGR0 : NTASI_GIC_REDIST_ICFGR1;
    *shift = (uint8_t)((intid % 16u) * 2u);

    return NTASI_VGIC_OK;
}
