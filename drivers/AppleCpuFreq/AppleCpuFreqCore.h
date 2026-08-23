/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_CPUFREQ_H
#define NTASI_APPLE_CPUFREQ_H

/*
 * Apple CPU cluster DVFS / P-state control contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/cpufreq.c). This is
 * driver #15 in the driver roadmap ("CPUfreq" -> Windows "processor
 * power (CPPC-ish)"); it depends on PMGR (../apple-pmgr-core) being up first.
 *
 * cpufreq.c drives one 64-bit register per CPU cluster, CLUSTER_PSTATE, at a
 * fixed offset from that cluster's MMIO base (cpufreq.c:10):
 *
 *   #define CLUSTER_PSTATE 0x20020
 *
 * and these bitfields of it (cpufreq.c:12-22, m1n1 BIT()/GENMASK() convention
 * -- GENMASK(msb,lsb) is a contiguous field spanning bits lsb..msb inclusive):
 *
 *   #define CLUSTER_PSTATE_FIXED_FREQ_PLL_RECLOCK BIT(42)
 *   #define CLUSTER_PSTATE_BUSY                   BIT(31)
 *   #define CLUSTER_PSTATE_SET                    BIT(25)
 *   #define CLUSTER_PSTATE_M2_APSC_DIS            BIT(23)
 *   #define CLUSTER_PSTATE_M1_APSC_DIS            BIT(22)
 *   #define CLUSTER_PSTATE_UNK_M2                 BIT(22)
 *   #define CLUSTER_PSTATE_UNK_M1                 BIT(20)
 *   #define CLUSTER_PSTATE_DESIRED2               GENMASK(15, 12)
 *   #define CLUSTER_PSTATE_APSC_BUSY              BIT(7)
 *   #define CLUSTER_PSTATE_DESIRED1               GENMASK(4, 0)
 *   #define CLUSTER_PSTATE_DESIRED1_S5L8960X      GENMASK(24, 22)
 *
 * (CLUSTER_PSTATE_UNK_M2 and CLUSTER_PSTATE_M1_APSC_DIS are the same bit,
 * BIT(22), under two names for two different chip generations -- that
 * aliasing is m1n1's, transcribed verbatim, not a typo here.)
 *
 * set_pstate() (cpufreq.c:80-130) is the "set pstate" write. It reads the
 * 64-bit register, and if the field it reads back does not already equal the
 * target index, rebuilds the register with the SET bit forced on and the
 * target index packed into the DESIRED field(s), then writes it back and
 * polls CLUSTER_PSTATE_BUSY down to 0 (timeout CLUSTER_SWITCH_TIMEOUT == 400,
 * cpufreq.c:28). Which DESIRED field(s) get read/written is chip-generation
 * dependent -- three shapes, taken directly from cpufreq.c's switch:
 *
 *   1. S5L8960X, T7000, T7001 (cpufreq.c:85-91):
 *        val = (val & ~DESIRED1_S5L8960X) | SET | FIELD_PREP(DESIRED1_S5L8960X, pstate)
 *   2. S8000/S8001/S8003, T8010-T8015, T8103, T6000-T6002 (cpufreq.c:92-105,
 *      falls through into case 3 below -- BOTH fields get the same value):
 *        val = (val & ~DESIRED2) | SET | FIELD_PREP(DESIRED2, pstate)
 *        val = (val & ~DESIRED1) | SET | FIELD_PREP(DESIRED1, pstate)
 *   3. T8112, T6020-T6022, T6030/T6031/T6034, T8122 (cpufreq.c:106-116):
 *        val = (val & ~DESIRED1) | SET | FIELD_PREP(DESIRED1, pstate)
 *
 * In every generation, readback/comparison (pstate_reg_to_pstate(),
 * cpufreq.c:47-78) uses DESIRED1_S5L8960X for group 1 and plain DESIRED1 for
 * groups 2 and 3 -- DESIRED2 is write-only (never read back to decide whether
 * a switch is needed). T6050 (the M5 Pro target of this port) is not yet a
 * named case in cpufreq.c's switch; going by the M2-and-later grouping (group
 * 3: T8112 onward), the seam's `ntasi_cpufreq_params_single` set is the
 * expected shape for it, but which literal set applies is an ADT/firmware
 * fact this seam does not decide -- see cpufreq_get_clusters()/
 * cpufreq_get_features() in cpufreq.c, which switch on chip_id.
 *
 * Each cluster's MMIO base ("cluster->base", struct cluster_t, cpufreq.c:30-
 * 36) is a bare per-chip literal in cpufreq.c's static tables (e.g.
 * t8103_clusters[], t6000_clusters[], t6002_clusters[], cpufreq.c:316-373) --
 * not computed by a formula in cpufreq.c, and not present at all for T6050.
 * Diffing those literals shows the addressing IS regular within one die
 * (consecutive P/E-clusters step by a fixed stride) and across dies (a second
 * die is offset by a fixed die stride), e.g.:
 *   T8103 (1 die, 2 clusters):   ECPU 0x210e00000, PCPU 0x211e00000
 *                                 -> stride 0x1000000
 *   T6002 (2 dies, 3 clusters each): ECPU0 0x0210e00000 ... PCPU1 0x0212e00000
 *                                 (stride 0x1000000 within die 0), then
 *                                 ECPU1 0x2210e00000 = ECPU0 + 0x2000000000
 *                                 (die stride), PCPU2/PCPU3 likewise offset.
 *   T8015 (older, different generation): ECPU 0x208e00000, PCPU 0x208e80000
 *                                 -> stride 0x80000 (NOT the same as T8103's).
 * The stride is therefore chip-specific -- not a constant this seam may
 * assume -- so it is exposed as a parameter, not hard-coded; the actual
 * T6050 cluster base addresses come from the ADT at runtime.
 *
 * cpufreq.c does not itself read a pstate-count/frequency table from the ADT
 * anywhere in this file -- the pstate index it writes is a small per-chip
 * integer baked into cluster_t.apsc_pstate/default_pstate (e.g. T8103: apsc=1,
 * default ECPU=5/PCPU=7), and no Hz value ever appears in cpufreq.c. The only
 * hardware-imposed bound on a pstate index is the width of the DESIRED field
 * it gets packed into (3/4/5 bits depending on generation, matching the
 * GPL apple-soc-cpufreq.c's `max_pstate` values of 7/15/31 respectively --
 * cross-checked as a behavioral reference only, no code copied from it). The
 * actual number of *valid* pstates for a given cluster is an ADT fact (the
 * OS-visible pstate/frequency table, consumed elsewhere, e.g. via OPP tables
 * built from ADT `cpu-pstate*`/`voltage-states*` properties); this seam's
 * encoder therefore takes an optional `table_size` so a caller who has loaded
 * that ADT table can reject an index beyond it, on top of the fixed
 * hardware field-width bound it always enforces. No T6050 frequency is
 * hard-coded here.
 *
 * Pure C, no MMIO/UEFI/WDK dependencies.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* GENMASK(h,l): contiguous bit field, bits l..h inclusive (m1n1 types.h),
 * matching the convention used by every other seam in this repo. */
#define NTASI_CPUFREQ_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & \
     (((uint64_t)~0ull) >> (63 - (h))))

/* CLUSTER_PSTATE register offset from a cluster's MMIO base (cpufreq.c:10). */
#define NTASI_CPUFREQ_CLUSTER_PSTATE_OFF 0x20020ull

/* CLUSTER_PSTATE bitfields, transcribed verbatim from cpufreq.c:12-22. The
 * register is accessed as a 64-bit quantity (read64/write64 in set_pstate()),
 * hence FIXED_FREQ_PLL_RECLOCK at bit 42 is representable. */
#define NTASI_CPUFREQ_PSTATE_FIXED_FREQ_PLL_RECLOCK (1ull << 42)
#define NTASI_CPUFREQ_PSTATE_BUSY                   (1ull << 31)
#define NTASI_CPUFREQ_PSTATE_SET                    (1ull << 25)
#define NTASI_CPUFREQ_PSTATE_M2_APSC_DIS            (1ull << 23)
#define NTASI_CPUFREQ_PSTATE_M1_APSC_DIS            (1ull << 22)
#define NTASI_CPUFREQ_PSTATE_UNK_M2                 (1ull << 22) /* alias of M1_APSC_DIS bit, m1n1's naming */
#define NTASI_CPUFREQ_PSTATE_UNK_M1                 (1ull << 20)
#define NTASI_CPUFREQ_PSTATE_DESIRED2               NTASI_CPUFREQ_GENMASK(15, 12)
#define NTASI_CPUFREQ_PSTATE_APSC_BUSY              (1ull << 7)
#define NTASI_CPUFREQ_PSTATE_DESIRED1               NTASI_CPUFREQ_GENMASK(4, 0)
#define NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X      NTASI_CPUFREQ_GENMASK(24, 22)

/* poll64() iteration timeout used by set_pstate() (cpufreq.c:28); the polling
 * loop itself is a runtime concern left to the caller, not modeled here. */
#define NTASI_CPUFREQ_SWITCH_TIMEOUT 400u

enum ntasi_cpufreq_status {
    NTASI_CPUFREQ_OK = 0,
    NTASI_CPUFREQ_ERR_ARGUMENT = -1,    /* NULL params/out pointer */
    NTASI_CPUFREQ_ERR_FIELD_RANGE = -2, /* pstate index does not fit the DESIRED field's bit width */
    NTASI_CPUFREQ_ERR_TABLE_RANGE = -3, /* pstate index >= caller-supplied (ADT) table_size */
};

/*
 * The three P-state encoding shapes set_pstate()/pstate_reg_to_pstate() use,
 * keyed by chip_id group (cpufreq.c:47-78, 80-130):
 *   - S5L8960X   : DESIRED1_S5L8960X only (3-bit field, indices 0-7)
 *   - DUAL       : DESIRED2 (write-only) AND DESIRED1 (read+write), S8000
 *                  through T6002 -- the switch fallthrough at cpufreq.c:105
 *   - SINGLE     : DESIRED1 only, T8112 onward (the presumed T6050 shape)
 */
enum ntasi_cpufreq_gen {
    NTASI_CPUFREQ_GEN_S5L8960X = 0,
    NTASI_CPUFREQ_GEN_DUAL = 1,
    NTASI_CPUFREQ_GEN_SINGLE = 2,
};

struct ntasi_cpufreq_pstate_params {
    enum ntasi_cpufreq_gen gen;
    uint64_t desired_mask;  /* field read back by pstate_reg_to_pstate() and always written */
    uint64_t desired2_mask; /* DESIRED2: written but never read back; 0 if this generation has none */
};

/* Canonical parameter sets, transcribed from cpufreq.c's switch groupings. */
extern const struct ntasi_cpufreq_pstate_params ntasi_cpufreq_params_s5l8960x; /* S5L8960X, T7000, T7001 */
extern const struct ntasi_cpufreq_pstate_params ntasi_cpufreq_params_dual;     /* S8000..S8003, T8010..T8015, T8103, T6000..T6002 */
extern const struct ntasi_cpufreq_pstate_params ntasi_cpufreq_params_single;   /* T8112, T6020..T6022, T6030/T6031/T6034, T8122 */

/* Lowest set bit of a contiguous mask = the FIELD_PREP/FIELD_GET shift.
 * Returns 0 for a zero mask (e.g. desired2_mask on GEN_SINGLE/GEN_S5L8960X). */
uint32_t ntasi_cpufreq_field_shift(uint64_t mask);

/* Bit width of a contiguous mask (0 for a zero mask). This is the hardware
 * bound on any index packed into that field: legal values are
 * [0, (1 << width) - 1]. */
uint32_t ntasi_cpufreq_field_width(uint64_t mask);

/*
 * Cluster addressing. cpufreq.c hard-codes each cluster's MMIO base per known
 * chip_id (struct cluster_t tables); those literals fit
 * `base = origin + index * stride`, but the stride is chip-specific (see the
 * header comment above), so it is a parameter here, not a constant. Composing
 * this function twice (die, then cluster-within-die) reproduces a two-die
 * layout like T6002/T6022's -- see the README and tests.
 */
uint64_t ntasi_cpufreq_cluster_base(uint64_t origin, uint32_t index, uint64_t stride);

/* CLUSTER_PSTATE register address for a cluster: cluster_base + 0x20020. */
uint64_t ntasi_cpufreq_cluster_pstate_addr(uint64_t cluster_base);

/* pstate_reg_to_pstate(): the pstate index currently reflected in `reg`,
 * i.e. FIELD_GET(params->desired_mask, reg). */
uint32_t ntasi_cpufreq_pstate_decode(const struct ntasi_cpufreq_pstate_params *params, uint64_t reg);

/* set_pstate()'s guard: true iff `reg` does not already encode `pstate_index`
 * (i.e. a register write is needed at all). */
bool ntasi_cpufreq_pstate_needs_switch(const struct ntasi_cpufreq_pstate_params *params, uint64_t reg,
                                        uint32_t pstate_index);

/*
 * Build the exact CLUSTER_PSTATE value set_pstate() writes to move to
 * `pstate_index`, given the register's current value `old_reg`: clears
 * desired_mask (and desired2_mask, if this generation has one), ORs in
 * CLUSTER_PSTATE_SET, and packs `pstate_index` into desired_mask (and
 * desired2_mask, for GEN_DUAL, mirroring the switch fallthrough at
 * cpufreq.c:92-105). Every other bit of old_reg is preserved.
 *
 * `table_size` is the ADT-supplied count of valid pstates for this cluster
 * (0 if unknown / not enforced). Rejects rather than silently truncating:
 * NTASI_CPUFREQ_ERR_FIELD_RANGE if pstate_index does not fit desired_mask's
 * bit width, NTASI_CPUFREQ_ERR_TABLE_RANGE if table_size != 0 and
 * pstate_index >= table_size. On success writes *out_reg and returns
 * NTASI_CPUFREQ_OK; on failure *out_reg is left untouched.
 */
int ntasi_cpufreq_pstate_encode(const struct ntasi_cpufreq_pstate_params *params, uint64_t old_reg,
                                 uint32_t pstate_index, uint32_t table_size, uint64_t *out_reg);

/* CLUSTER_PSTATE_BUSY: true while a P-state switch is in flight (the
 * condition set_pstate() polls down to 0 after writing). */
bool ntasi_cpufreq_pstate_busy(uint64_t reg);

/* CLUSTER_PSTATE_APSC_BUSY: the field the "cpu-apsc" feature toggle polls
 * (cpufreq.c's feat_t entries for "cpu-apsc"). */
bool ntasi_cpufreq_apsc_busy(uint64_t reg);

/*
 * ---------------------------------------------------------------------------
 * t6020 (M2 Pro, J414s) instantiation + frequency tables.
 *
 * The scaffold above deliberately left chip specifics unresolved for T6050;
 * t6020 however IS a named cpufreq.c case (GEN_SINGLE, t6020_clusters[]:
 * ECPU0 0x210e00000 / PCPU0 0x211e00000 / PCPU1 0x212e00000), and its
 * p-state -> MHz tables are pinned by three agreeing sources:
 *   - live Mac ADT /arm-io/pmgr voltage-states1 (E) / voltage-states5 (P),
 *     decoded as MHz = 65536e9 / value / 1e6 (read 2026-08-14);
 *   - Linux t602x-common.dtsi blizzard_opp (levels 2..7) and avalanche_opp
 *     (levels 1..17);
 *   - live hardware: ECPU0 STATUS cur_ps=5 with PLL 2004 MHz, PCPU
 *     cur_ps=1 with PLL 702 MHz (i.e. E p-states start at 2, P at 1).
 *
 * Frequency readback, M2-generation register layout (same offsets Linux
 * apple-soc-cpufreq.c uses, rebased onto m1n1's cluster base convention):
 *   STATUS      = base + 0x20050, current p-state in bits 9:5 (t8112 shape)
 *   PLL_FACTOR  = base + 0x200c8, MHz = 12 * mult(31:16) / (div(15:0) + 1)
 * Verified against the live values quoted above.
 *
 * Cluster init, transcribed from cpufreq_init_cluster()'s T6020 arm
 * (cpufreq.c: write64(base + 0x440f8, 1); set64(base + 0x200f8, BIT(40))):
 * idempotent, m1n1 applies it on every Linux boot; the Windows path never
 * ran it, so the driver re-applies it at start.
 * ---------------------------------------------------------------------------
 */

#define NTASI_CPUFREQ_STATUS_OFF          0x20050ull
#define NTASI_CPUFREQ_PLL_FACTOR_OFF      0x200c8ull
#define NTASI_CPUFREQ_INIT_PMGR_OFF       0x440f8ull
#define NTASI_CPUFREQ_INIT_APSC_OFF       0x200f8ull
#define NTASI_CPUFREQ_INIT_APSC_BIT       (1ull << 40)

/* STATUS bits 9:5 = current p-state (t8112/M2-generation shape). */
uint32_t ntasi_cpufreq_status_cur_pstate(uint64_t status_reg);

/* PLL_FACTOR -> kHz: 12000 * mult / (div + 1); 0 for div-field pathologies. */
uint32_t ntasi_cpufreq_pll_khz(uint64_t pll_factor_reg);

struct ntasi_cpufreq_opp {
    uint32_t pstate;
    uint32_t mhz;
};

struct ntasi_cpufreq_cluster_desc {
    const char *name;
    uint32_t cpu_first;   /* first MADT logical UID in this cluster */
    uint32_t cpu_count;
    uint32_t pstate_min;  /* == opps[0].pstate */
    uint32_t pstate_max;  /* == opps[opp_count-1].pstate */
    const struct ntasi_cpufreq_opp *opps;
    uint32_t opp_count;
};

struct ntasi_cpufreq_chip_desc {
    const char *name;
    const struct ntasi_cpufreq_pstate_params *params;
    const struct ntasi_cpufreq_cluster_desc *clusters;
    uint32_t cluster_count;
};

extern const struct ntasi_cpufreq_chip_desc ntasi_cpufreq_chip_t6020;

/* MHz for a p-state (0 if the index is not in the table). */
uint32_t ntasi_cpufreq_mhz_for_pstate(const struct ntasi_cpufreq_cluster_desc *desc,
                                      uint32_t pstate);

/* Lowest p-state whose MHz >= target_mhz, clamped into the table. */
uint32_t ntasi_cpufreq_pstate_for_mhz(const struct ntasi_cpufreq_cluster_desc *desc,
                                      uint32_t target_mhz);

/*
 * Governor. Pure decision logic: the caller samples per-cluster busy%
 * (max over member CPUs) and the current p-state; this returns the p-state
 * to program. Scaling shape:
 *   - busy >= saturation_pct: jump to max (a pegged core gets the ceiling
 *     immediately -- proportional scaling alone under-ramps from low clocks);
 *   - otherwise schedutil-style proportional: target_mhz =
 *     cur_mhz * busy * headroom / 10000, snapped up to the next p-state;
 *   - downshifts wait for down_hysteresis consecutive lower verdicts
 *     (state->down_ticks) so momentary idle dips don't thrash.
 */
enum ntasi_cpufreq_governor {
    NTASI_CPUFREQ_GOV_ONDEMAND = 0,
    NTASI_CPUFREQ_GOV_PERFORMANCE = 1,
    NTASI_CPUFREQ_GOV_POWERSAVE = 2,
    NTASI_CPUFREQ_GOV_USERSPACE = 3,
};

struct ntasi_cpufreq_gov_config {
    enum ntasi_cpufreq_governor governor;
    uint32_t headroom_pct;    /* proportional headroom, percent (default 125) */
    uint32_t saturation_pct;  /* busy% that means "give it everything" (default 90) */
    uint32_t down_hysteresis; /* consecutive samples before a downshift (default 3) */
    uint32_t pstate_min;      /* clamps, within the cluster desc's table */
    uint32_t pstate_max;
};

struct ntasi_cpufreq_gov_state {
    uint32_t down_ticks;
    uint32_t pending_down_pstate;
};

/* Clamp helper: cfg min/max intersected with the cluster's table range. */
uint32_t ntasi_cpufreq_gov_clamp(const struct ntasi_cpufreq_cluster_desc *desc,
                                 const struct ntasi_cpufreq_gov_config *cfg,
                                 uint32_t pstate);

uint32_t ntasi_cpufreq_governor_target(const struct ntasi_cpufreq_cluster_desc *desc,
                                       const struct ntasi_cpufreq_gov_config *cfg,
                                       struct ntasi_cpufreq_gov_state *state,
                                       uint32_t cur_pstate,
                                       uint32_t busy_pct);

/* Key masks, pinned at compile time against cpufreq.c's literal values. */
_Static_assert(NTASI_CPUFREQ_CLUSTER_PSTATE_OFF == 0x20020ull, "CLUSTER_PSTATE, cpufreq.c:10");
_Static_assert(NTASI_CPUFREQ_PSTATE_BUSY == 0x0000000080000000ull, "CLUSTER_PSTATE_BUSY = BIT(31), cpufreq.c:13");
_Static_assert(NTASI_CPUFREQ_PSTATE_SET == 0x0000000002000000ull, "CLUSTER_PSTATE_SET = BIT(25), cpufreq.c:14");
_Static_assert(NTASI_CPUFREQ_PSTATE_DESIRED1 == 0x000000000000001full,
               "CLUSTER_PSTATE_DESIRED1 = GENMASK(4,0), cpufreq.c:21");
_Static_assert(NTASI_CPUFREQ_PSTATE_DESIRED2 == 0x000000000000f000ull,
               "CLUSTER_PSTATE_DESIRED2 = GENMASK(15,12), cpufreq.c:19");
_Static_assert(NTASI_CPUFREQ_PSTATE_DESIRED1_S5L8960X == 0x0000000001c00000ull,
               "CLUSTER_PSTATE_DESIRED1_S5L8960X = GENMASK(24,22), cpufreq.c:22");
_Static_assert(NTASI_CPUFREQ_PSTATE_APSC_BUSY == 0x0000000000000080ull,
               "CLUSTER_PSTATE_APSC_BUSY = BIT(7), cpufreq.c:20");

#endif
