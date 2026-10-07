/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC_MSI_PLATFORM_H
#define NTASI_AIC_MSI_PLATFORM_H
#include "aic2_platform.h"

/* T6050 numbers match the J714s Linux apple-x1n1 PCI host: 32 edge
 * interrupts at AIC 0x720, message address 0xfffff000, data 0..31.
 * This describes the native PCI decoder, not a synthetic interrupt route. */
struct ntasi_msi_profile {
    uint32_t first, last, nr_irq;
};

static inline int ntasi_msi_profile(uint32_t generation, uint32_t chip,
                                    uint32_t nr_irq,
                                    struct ntasi_msi_profile *out)
{
    if (!out) return 0;
    if (ntasi_aic2_is_t6020_m2_pro_msi_profile(generation, chip, nr_irq)) {
        *out = (struct ntasi_msi_profile){1672, 1704, 1961};
        return 1;
    }
    if (generation == 3 && chip == UINT32_C(0x6050) && nr_irq == 3104) {
        *out = (struct ntasi_msi_profile){1824, 1856, 3104};
        return 1;
    }
    return 0;
}

static inline int ntasi_msi_initial(const struct ntasi_msi_profile *p,
    uint32_t id, struct ntasi_aic2_hal_line_range *r, size_t capacity)
{
    if (!p || !r || capacity < 3 || p->first <= 1024 ||
        p->last <= p->first || p->last - p->first != 32 ||
        p->nr_irq <= p->last) return -1;
    r[0] = (struct ntasi_aic2_hal_line_range){
        id, 4, p->first, NTASI_AIC2_HAL_LINE_STANDARD_PIN,
        NTASI_AIC2_HAL_LINE_SUBTYPE_NONE, id, 4, 0, 0, 0};
    r[1] = (struct ntasi_aic2_hal_line_range){
        id, p->first, p->last, NTASI_AIC2_HAL_LINE_MSI,
        NTASI_AIC2_HAL_LINE_SUBTYPE_V2M, id, p->first,
        UINT64_C(0xfffff000), 0, 0};
    r[2] = (struct ntasi_aic2_hal_line_range){
        id, p->last, p->nr_irq, NTASI_AIC2_HAL_LINE_STANDARD_PIN,
        NTASI_AIC2_HAL_LINE_SUBTYPE_NONE, id, p->last, 0, 0, 0};
    return 0;
}

static inline int ntasi_msi_range_equal(
    const struct ntasi_aic2_hal_line_range *a,
    const struct ntasi_aic2_hal_line_range *b)
{
    return a->controller_id == b->controller_id &&
        a->min_line == b->min_line && a->max_line == b->max_line &&
        a->type == b->type && a->subtype == b->subtype &&
        a->controller_id_for_output == b->controller_id_for_output &&
        a->gsi_base == b->gsi_base && a->msi_address == b->msi_address &&
        a->msi_data == b->msi_data &&
        a->requires_generate_message == b->requires_generate_message;
}

static inline int ntasi_msi_graft(const struct ntasi_msi_profile *p,
    struct ntasi_aic2_hal_line_range *r, size_t count,
    uint32_t carrier_max, uint32_t mature_id)
{
    struct ntasi_aic2_hal_line_range expected[3];
    size_t i;
    if (!r || count != 3 || carrier_max != 1024 ||
        ntasi_msi_initial(p, r[0].controller_id, expected, 3)) return -1;
    for (i = 0; i < 3; ++i)
        if (!ntasi_msi_range_equal(r + i, expected + i)) return -1;
    r[0].min_line = carrier_max;
    r[0].gsi_base = carrier_max;
    for (i = 0; i < 3; ++i) r[i].controller_id = mature_id;
    return 0;
}
#endif
