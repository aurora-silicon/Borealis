/* SPDX-License-Identifier: MIT */
#include "AppleCpuFreqCore.h"

/* Additional constants pinned here (not part of the public API surface but
 * still exact m1n1 literals, cpufreq.c:12,15-18,28), so a change to the
 * header's transcription is caught even where no runtime function reads
 * them. */
_Static_assert(NTASI_CPUFREQ_PSTATE_FIXED_FREQ_PLL_RECLOCK == (1ull << 42),
               "CLUSTER_PSTATE_FIXED_FREQ_PLL_RECLOCK = BIT(42), cpufreq.c:12");
_Static_assert(NTASI_CPUFREQ_PSTATE_M2_APSC_DIS == 0x0000000000800000ull,
               "CLUSTER_PSTATE_M2_APSC_DIS = BIT(23), cpufreq.c:15");
_Static_assert(NTASI_CPUFREQ_PSTATE_M1_APSC_DIS == 0x0000000000400000ull,
               "CLUSTER_PSTATE_M1_APSC_DIS = BIT(22), cpufreq.c:16");
_Static_assert(NTASI_CPUFREQ_PSTATE_UNK_M2 == NTASI_CPUFREQ_PSTATE_M1_APSC_DIS,
               "CLUSTER_PSTATE_UNK_M2 aliases BIT(22), same as M1_APSC_DIS, cpufreq.c:17");
_Static_assert(NTASI_CPUFREQ_PSTATE_UNK_M1 == 0x0000000000100000ull,
               "CLUSTER_PSTATE_UNK_M1 = BIT(20), cpufreq.c:18");
_Static_assert(NTASI_CPUFREQ_SWITCH_TIMEOUT == 400u, "CLUSTER_SWITCH_TIMEOUT, cpufreq.c:28");

/* Field widths implied by the masks above, cross-checked against the GPL
 * apple-soc-cpufreq.c's per-chip max_pstate (behavioral reference only, no
 * code copied): DESIRED1_S5L8960X is 3 bits (max index 7, soc_s5l8960x_info
 * .max_pstate = 7); DESIRED2 is 4 bits (max index 15, soc_t8103_info
 * .max_pstate = 15); DESIRED1 is 5 bits (max index 31, soc_t8112_info
 * .max_pstate = 31). */
_Static_assert(NTASI_CPUFREQ_GENMASK(24, 22) == NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X, "3-bit field");
_Static_assert(NTASI_CPUFREQ_GENMASK(15, 12) == NTASI_CPUFREQ_PSTATE_DESIRED2, "4-bit field");
_Static_assert(NTASI_CPUFREQ_GENMASK(4, 0) == NTASI_CPUFREQ_PSTATE_DESIRED1, "5-bit field");

const struct ntasi_cpufreq_pstate_params ntasi_cpufreq_params_s5l8960x = {
    .gen = NTASI_CPUFREQ_GEN_S5L8960X,
    .desired_mask = NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X,
    .desired2_mask = 0,
};

const struct ntasi_cpufreq_pstate_params ntasi_cpufreq_params_dual = {
    .gen = NTASI_CPUFREQ_GEN_DUAL,
    .desired_mask = NTASI_CPUFREQ_PSTATE_DESIRED1,
    .desired2_mask = NTASI_CPUFREQ_PSTATE_DESIRED2,
};

const struct ntasi_cpufreq_pstate_params ntasi_cpufreq_params_single = {
    .gen = NTASI_CPUFREQ_GEN_SINGLE,
    .desired_mask = NTASI_CPUFREQ_PSTATE_DESIRED1,
    .desired2_mask = 0,
};

uint32_t ntasi_cpufreq_field_shift(uint64_t mask)
{
    uint32_t shift = 0;

    if (mask == 0)
        return 0;
    while ((mask & 1ull) == 0) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

uint32_t ntasi_cpufreq_field_width(uint64_t mask)
{
    uint32_t width = 0;

    while (mask != 0) {
        width += (uint32_t)(mask & 1ull);
        mask >>= 1;
    }
    return width;
}

uint64_t ntasi_cpufreq_cluster_base(uint64_t origin, uint32_t index, uint64_t stride)
{
    return origin + (uint64_t)index * stride;
}

uint64_t ntasi_cpufreq_cluster_pstate_addr(uint64_t cluster_base)
{
    return cluster_base + NTASI_CPUFREQ_CLUSTER_PSTATE_OFF;
}

uint32_t ntasi_cpufreq_pstate_decode(const struct ntasi_cpufreq_pstate_params *params, uint64_t reg)
{
    if (params == NULL || params->desired_mask == 0)
        return 0;
    uint32_t shift = ntasi_cpufreq_field_shift(params->desired_mask);
    return (uint32_t)((reg & params->desired_mask) >> shift);
}

bool ntasi_cpufreq_pstate_needs_switch(const struct ntasi_cpufreq_pstate_params *params, uint64_t reg,
                                        uint32_t pstate_index)
{
    return ntasi_cpufreq_pstate_decode(params, reg) != pstate_index;
}

int ntasi_cpufreq_pstate_encode(const struct ntasi_cpufreq_pstate_params *params, uint64_t old_reg,
                                 uint32_t pstate_index, uint32_t table_size, uint64_t *out_reg)
{
    if (params == NULL || out_reg == NULL || params->desired_mask == 0)
        return NTASI_CPUFREQ_ERR_ARGUMENT;

    uint32_t width = ntasi_cpufreq_field_width(params->desired_mask);
    /* width <= 5 for every real generation, so this never overflows. */
    uint64_t max_encodable = (1ull << width) - 1ull;
    if ((uint64_t)pstate_index > max_encodable)
        return NTASI_CPUFREQ_ERR_FIELD_RANGE;

    if (table_size != 0 && pstate_index >= table_size)
        return NTASI_CPUFREQ_ERR_TABLE_RANGE;

    uint32_t shift1 = ntasi_cpufreq_field_shift(params->desired_mask);
    uint64_t val = old_reg;
    val &= ~params->desired_mask;
    val |= NTASI_CPUFREQ_PSTATE_SET;
    val |= ((uint64_t)pstate_index << shift1) & params->desired_mask;

    if (params->desired2_mask != 0) {
        uint32_t shift2 = ntasi_cpufreq_field_shift(params->desired2_mask);
        val &= ~params->desired2_mask;
        val |= ((uint64_t)pstate_index << shift2) & params->desired2_mask;
    }

    *out_reg = val;
    return NTASI_CPUFREQ_OK;
}

bool ntasi_cpufreq_pstate_busy(uint64_t reg)
{
    return (reg & NTASI_CPUFREQ_PSTATE_BUSY) != 0;
}

bool ntasi_cpufreq_apsc_busy(uint64_t reg)
{
    return (reg & NTASI_CPUFREQ_PSTATE_APSC_BUSY) != 0;
}
