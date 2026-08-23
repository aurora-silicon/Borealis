/* Copyright (c) 2026 Aurora Silicon */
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

/* --------------------------------------------------------------------------
 * t6020 (M2 Pro, J414s) tables + frequency readback + governor.
 * Provenance for every number is in AppleCpuFreqCore.h's t6020 section.
 * -------------------------------------------------------------------------- */

uint32_t ntasi_cpufreq_status_cur_pstate(uint64_t status_reg)
{
    return (uint32_t)((status_reg >> 5) & 0x1full);
}

uint32_t ntasi_cpufreq_pll_khz(uint64_t pll_factor_reg)
{
    uint32_t mult = (uint32_t)((pll_factor_reg >> 16) & 0xffffull);
    uint32_t div = (uint32_t)(pll_factor_reg & 0xffffull);

    /* div is +1-encoded; the +1 makes division by zero impossible, but a
     * saturated div field would mean a nonsense readback, not a real clock. */
    if (div == 0xffffu)
        return 0;
    return (uint32_t)((12000ull * mult) / (div + 1u));
}

/* E-cluster (Blizzard): ADT voltage-states1 / DT blizzard_opp, levels 2..7. */
static const struct ntasi_cpufreq_opp ntasi_t6020_e_opps[] = {
    {2, 912}, {3, 1284}, {4, 1752}, {5, 2004}, {6, 2256}, {7, 2424},
};

/* P-clusters (Avalanche): ADT voltage-states5 / DT avalanche_opp, 1..17. */
static const struct ntasi_cpufreq_opp ntasi_t6020_p_opps[] = {
    {1, 702},   {2, 948},   {3, 1188},  {4, 1452},  {5, 1704},  {6, 1968},
    {7, 2208},  {8, 2400},  {9, 2568},  {10, 2724}, {11, 2868}, {12, 3000},
    {13, 3132}, {14, 3264}, {15, 3360}, {16, 3408}, {17, 3504},
};

#define NTASI_T6020_E_OPP_COUNT \
    ((uint32_t)(sizeof(ntasi_t6020_e_opps) / sizeof(ntasi_t6020_e_opps[0])))
#define NTASI_T6020_P_OPP_COUNT \
    ((uint32_t)(sizeof(ntasi_t6020_p_opps) / sizeof(ntasi_t6020_p_opps[0])))

/* Cluster order and cpu_first/cpu_count follow the MADT logical UIDs
 * (T6020J414sTopology.h: CPU0-3 Blizzard, CPU4-6 Avalanche0, CPU7-9
 * Avalanche1) and m1n1 t6020_clusters[] window order (ECPU0/PCPU0/PCPU1),
 * which is also the ACPI NTAS0031 _CRS window order. */
static const struct ntasi_cpufreq_cluster_desc ntasi_t6020_clusters[] = {
    {"ECPU0", 0, 4, 2, 7, ntasi_t6020_e_opps, NTASI_T6020_E_OPP_COUNT},
    {"PCPU0", 4, 3, 1, 17, ntasi_t6020_p_opps, NTASI_T6020_P_OPP_COUNT},
    {"PCPU1", 7, 3, 1, 17, ntasi_t6020_p_opps, NTASI_T6020_P_OPP_COUNT},
};

const struct ntasi_cpufreq_chip_desc ntasi_cpufreq_chip_t6020 = {
    .name = "t6020",
    .params = &ntasi_cpufreq_params_single,
    .clusters = ntasi_t6020_clusters,
    .cluster_count =
        (uint32_t)(sizeof(ntasi_t6020_clusters) / sizeof(ntasi_t6020_clusters[0])),
};

uint32_t ntasi_cpufreq_mhz_for_pstate(const struct ntasi_cpufreq_cluster_desc *desc,
                                      uint32_t pstate)
{
    uint32_t i;

    if (desc == NULL)
        return 0;
    for (i = 0; i < desc->opp_count; i++) {
        if (desc->opps[i].pstate == pstate)
            return desc->opps[i].mhz;
    }
    return 0;
}

uint32_t ntasi_cpufreq_pstate_for_mhz(const struct ntasi_cpufreq_cluster_desc *desc,
                                      uint32_t target_mhz)
{
    uint32_t i;

    if (desc == NULL || desc->opp_count == 0)
        return 0;
    for (i = 0; i < desc->opp_count; i++) {
        if (desc->opps[i].mhz >= target_mhz)
            return desc->opps[i].pstate;
    }
    return desc->opps[desc->opp_count - 1].pstate;
}

uint32_t ntasi_cpufreq_gov_clamp(const struct ntasi_cpufreq_cluster_desc *desc,
                                 const struct ntasi_cpufreq_gov_config *cfg,
                                 uint32_t pstate)
{
    uint32_t lo = desc->pstate_min;
    uint32_t hi = desc->pstate_max;

    if (cfg != NULL) {
        if (cfg->pstate_min > lo)
            lo = cfg->pstate_min;
        if (cfg->pstate_max != 0 && cfg->pstate_max < hi)
            hi = cfg->pstate_max;
    }
    if (lo > hi)
        lo = hi;
    if (pstate < lo)
        return lo;
    if (pstate > hi)
        return hi;
    return pstate;
}

uint32_t ntasi_cpufreq_governor_target(const struct ntasi_cpufreq_cluster_desc *desc,
                                       const struct ntasi_cpufreq_gov_config *cfg,
                                       struct ntasi_cpufreq_gov_state *state,
                                       uint32_t cur_pstate,
                                       uint32_t busy_pct)
{
    uint32_t want;
    uint32_t cur_mhz;
    uint64_t target_mhz;

    if (desc == NULL || cfg == NULL || state == NULL)
        return cur_pstate;

    switch (cfg->governor) {
    case NTASI_CPUFREQ_GOV_PERFORMANCE:
        return ntasi_cpufreq_gov_clamp(desc, cfg, desc->pstate_max);
    case NTASI_CPUFREQ_GOV_POWERSAVE:
        return ntasi_cpufreq_gov_clamp(desc, cfg, desc->pstate_min);
    case NTASI_CPUFREQ_GOV_USERSPACE:
        /* The caller programs p-states explicitly; hold what is set. */
        return ntasi_cpufreq_gov_clamp(desc, cfg, cur_pstate);
    case NTASI_CPUFREQ_GOV_ONDEMAND:
        break;
    default:
        return ntasi_cpufreq_gov_clamp(desc, cfg, cur_pstate);
    }

    if (busy_pct > 100u)
        busy_pct = 100u;

    if (busy_pct >= cfg->saturation_pct) {
        want = desc->pstate_max;
    } else {
        cur_mhz = ntasi_cpufreq_mhz_for_pstate(desc, cur_pstate);
        if (cur_mhz == 0) {
            /* Current p-state is outside the table (e.g. firmware left a
             * state we do not model): recover by scaling from the floor. */
            cur_mhz = desc->opps[0].mhz;
        }
        target_mhz = ((uint64_t)cur_mhz * busy_pct * cfg->headroom_pct) / 10000ull;
        want = ntasi_cpufreq_pstate_for_mhz(desc, (uint32_t)target_mhz);
    }
    want = ntasi_cpufreq_gov_clamp(desc, cfg, want);

    if (want > cur_pstate) {
        state->down_ticks = 0;
        state->pending_down_pstate = 0;
        return want;
    }
    if (want == cur_pstate) {
        state->down_ticks = 0;
        state->pending_down_pstate = 0;
        return cur_pstate;
    }

    /* want < cur: require down_hysteresis consecutive lower verdicts, and
     * take the HIGHEST of them so one deep-idle sample inside the window
     * cannot drag a still-busy cluster to the floor. */
    if (state->down_ticks == 0 || want > state->pending_down_pstate)
        state->pending_down_pstate = want;
    state->down_ticks++;
    if (state->down_ticks >= cfg->down_hysteresis) {
        want = state->pending_down_pstate;
        state->down_ticks = 0;
        state->pending_down_pstate = 0;
        return want;
    }
    return cur_pstate;
}
