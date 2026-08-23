/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_HWDATA_PERF_H
#define NTASI_AGX_HWDATA_PERF_H

/*
 * AGXHWDataB power/frequency tables for T602x / G14X, built at runtime from
 * the live ADT's /arm-io/sgx perf-state properties.
 *
 * ---------------------------------------------------------------------------
 * WHY THIS EXISTS
 * ---------------------------------------------------------------------------
 * This is the second brick of the same job `agx-hwdata-iomap-core` started:
 * making AppleAgxGpu build HwDataA/HwDataB/Globals ITSELF instead of demanding
 * them as opaque preboot blobs in DRAM.
 *
 * That demand is the live bring-up blocker, and both sides of the boot chain
 * now say so in their own words:
 *
 *   - Driver side, cores/agx-initdata-core/agx_initdata.h:799-802 --
 *       "The power/calibration blocks (HwDataA, HwDataB, Globals) remain
 *        opaque here and must be supplied as the exact m1n1/Asahi-generated
 *        13.5 blobs".
 *     src/driver/firmware.c:274 then calls
 *     ntasi_agx_initdata_g14x_v13_5_calibration_blobs_validate(), which
 *     REJECTS an all-zero payload by design.
 *
 *   - Firmware side, Mu AcpiPlatformDxe/AcpiPlatform.c:711-717 --
 *       "in Asahi these three are not preboot carveouts at all. HwDataA/
 *        HwDataB/Globals are AGX *initdata* structures the GPU driver builds
 *        itself at runtime from the ADT's power/perf tables; m1n1 only
 *        forwards those tables (as DT properties), it never allocates a region
 *        for them. If AppleAgxGpu built them the same way, resources 5-7 would
 *        not need to exist at all".
 *
 * Mu has, since 2026-07-31, published NTAS0023 with hw_data_a/hw_data_b/
 * globals backed by ZERO-FILLED EfiReservedMemoryType pages, precisely so the
 * machine reaches the one gate that names the missing thing. Measured on the
 * secondary UART across 45 boots:
 *
 *     AppleAgxGpu: hw_data_a: missing ADT property "hw-data-a-base" on
 *                  /arm-io/sgx; GPU degraded
 *
 * So the blobs do not exist and will not exist on this boot path. Computing
 * them is the only way forward, and this core supplies the part of HwDataB
 * that is derived from live ADT data rather than from per-SoC constants.
 *
 * ---------------------------------------------------------------------------
 * PROVENANCE  (all VERIFIED, read directly from the local checkouts)
 * ---------------------------------------------------------------------------
 * Reference: the sibling m1n1 fork (MIT).
 *
 *   - The derivation loop this core reimplements, field for field:
 *       proxyclient/m1n1/agx/initdata.py:519-568  (inside `build_initdata`)
 *   - `perf-states` wire layout -- u32 freq then u32 volt, 8 bytes/entry:
 *       proxyclient/m1n1/adt.py:148-151   (`GPUPerfState`)
 *       src/kboot_gpu.c:25-28             (`struct perf_state`)
 *   - `cs-perf-states` / `afr-perf-states` wire layout -- note the entries are
 *     u64 VOLT FIRST then u64 freq, the opposite order to the 32-bit table:
 *       proxyclient/m1n1/adt.py:153-163   (`GPUPerfState64`, `GPUPerfStates64`)
 *       src/kboot_gpu.c:30-39             (`struct aux_perf_state`,
 *                                          `struct aux_perf_states`)
 *   - The required blob length rule:
 *       src/kboot_gpu.c:569-577
 *         len(perf-states) == 8 * perf-state-count * perf-state-table-count
 *   - T6020 chip constants (`min_sram_volt`, `rel_max_powers`):
 *       proxyclient/m1n1/agx/initdata.py:404-407, 451
 *   - `gpu-perf-base-pstate` defaulting to 3 when absent:
 *       proxyclient/m1n1/agx/initdata.py:524
 *   - `max_pstate` comes from ADT `gpu-num-perf-states`, NOT from
 *     perf-state-count:
 *       proxyclient/m1n1/fw/agx/initdata.py:1376 (`self.max_pstate =
 *       sgx.gpu_num_perf_states`)
 *
 * ---------------------------------------------------------------------------
 * THREE ASYMMETRIES THAT LOOK LIKE BUGS AND ARE NOT
 * ---------------------------------------------------------------------------
 * Each is reproduced deliberately and pinned by a test, because "tidying" any
 * of them silently corrupts every field after it in a version-locked struct.
 *
 * 1. VOLTAGE UNITS DIFFER BETWEEN TABLES. The main table's `volt` is copied
 *    verbatim; the cs/afr tables' `volt` is divided by 1000. initdata.py:519
 *    vs :548 and :561. This core does the same and does not normalise.
 *
 * 2. THE MAIN VOLTAGE ROW IS 8 WIDE BUT ONLY `table_count` ENTRIES ARE REAL.
 *    m1n1 seeds all 8 lanes with perf_states[i].volt and then overwrites only
 *    lanes 1..table_count-1 (initdata.py:530-531). With T6020's table_count of
 *    2 that leaves lanes 2..7 holding a COPY of lane 0, not zero. Zeroing them
 *    would be the natural "cleanup" and would be wrong.
 *
 * 3. SRAM VOLTAGE FLOORS COME FROM DIFFERENT PLACES. The main table floors
 *    against the per-SoC constant `min_sram_volt` (790 for 0x6020); the cs/afr
 *    tables floor against the value carried INSIDE their own blob, and only
 *    for nonzero lanes -- a zero pad lane stays zero rather than being lifted
 *    to the floor (initdata.py:532, :551, :564).
 *
 * ---------------------------------------------------------------------------
 * WHAT THIS CORE DOES NOT DO
 * ---------------------------------------------------------------------------
 * It does not lay out the AGXHWDataB wire struct and it does not write any
 * firmware-visible memory. It converts ADT bytes into validated, typed tables;
 * the caller places them at the offsets the version-locked struct dictates.
 * The remaining HwDataB scalars, all of HwDataA, and Globals are still
 * outstanding -- see README.md.
 *
 * Pure C11, no OS headers, host-compilable and host-tested, per cores/.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Asahi's firmware ABI carries at most 16 main and cs p-states, 8 afr. */
#define NTASI_AGX_PERF_MAX_STATES 16u
#define NTASI_AGX_PERF_MAX_AFR_STATES 8u

/* Voltage lanes per main-table p-state (m1n1 `volt = [ps.volt] * 8`). */
#define NTASI_AGX_PERF_VOLT_LANES 8u

/* cs/afr rows are [value, 0] -- two lanes, the second always zero. */
#define NTASI_AGX_PERF_AUX_VOLT_LANES 2u

/* Wire sizes. The 32-bit main entry is freq-then-volt; the 64-bit aux entry
 * is volt-then-freq. See PROVENANCE. */
#define NTASI_AGX_PERF_STATE_WIRE_SIZE 8u
#define NTASI_AGX_PERF_AUX_STATE_WIRE_SIZE 16u
#define NTASI_AGX_PERF_AUX_HEADER_WIRE_SIZE 16u

/* m1n1 initdata.py:522 -- the `k` constant written to every unk_9b4 lane. */
#define NTASI_AGX_PERF_UNK_9B4_CONSTANT 1.02f

/* m1n1 initdata.py:524 -- used when `gpu-perf-base-pstate` is absent. */
#define NTASI_AGX_PERF_DEFAULT_BASE_PSTATE 3u

enum ntasi_agx_perf_status {
    NTASI_AGX_PERF_OK = 0,
    NTASI_AGX_PERF_ERR_ARGUMENT,     /* NULL pointer or NULL output          */
    NTASI_AGX_PERF_ERR_CHIP,         /* chip id not in the verified set      */
    NTASI_AGX_PERF_ERR_COUNT,        /* state or table count out of range    */
    NTASI_AGX_PERF_ERR_LENGTH,       /* blob length disagrees with counts    */
    NTASI_AGX_PERF_ERR_BASE_PSTATE,  /* base pstate not addressable          */
    NTASI_AGX_PERF_ERR_FREQ,         /* zero freq, or max == base (no span)  */
    NTASI_AGX_PERF_ERR_DIES,         /* aux table die count unsupported      */
};

/* One decoded main-table entry. Units are exactly the ADT's. */
struct ntasi_agx_perf_state {
    uint32_t freq_hz;
    uint32_t volt;
};

/* One decoded cs/afr entry. */
struct ntasi_agx_perf_aux_state {
    uint64_t volt;
    uint64_t freq_hz;
};

/*
 * The main-table half of AGXHWDataB, in firmware's own units.
 *
 * `count` lanes are populated; lanes [count, 16) are zero, which is what
 * firmware expects for an unused p-state. `max_pstate` is NOT derived here --
 * it comes from the separate ADT property `gpu-num-perf-states`.
 */
struct ntasi_agx_perf_main_tables {
    uint32_t count;
    uint32_t frequencies[NTASI_AGX_PERF_MAX_STATES];               /* MHz    */
    uint32_t voltages[NTASI_AGX_PERF_MAX_STATES]
                     [NTASI_AGX_PERF_VOLT_LANES];
    uint32_t voltages_sram[NTASI_AGX_PERF_MAX_STATES]
                          [NTASI_AGX_PERF_VOLT_LANES];
    uint32_t rel_max_powers[NTASI_AGX_PERF_MAX_STATES];
    uint32_t rel_boost_freqs[NTASI_AGX_PERF_MAX_STATES];
    float unk_9b4[NTASI_AGX_PERF_MAX_STATES];
};

/*
 * The cs or afr half. `lane_capacity` is 16 for cs and 8 for afr; the unused
 * tail is zero. `max_pstate` is `count - 1`, and is 0 with everything else
 * zero when the ADT carries no such table at all -- which is a legal
 * configuration, not an error (m1n1 initdata.py:543-546, :557-560).
 */
struct ntasi_agx_perf_aux_tables {
    bool present;
    uint32_t count;
    uint32_t max_pstate;
    uint32_t frequencies[NTASI_AGX_PERF_MAX_STATES];               /* MHz    */
    uint32_t voltages[NTASI_AGX_PERF_MAX_STATES]
                     [NTASI_AGX_PERF_AUX_VOLT_LANES];
    uint32_t voltages_sram[NTASI_AGX_PERF_MAX_STATES]
                          [NTASI_AGX_PERF_AUX_VOLT_LANES];
};

/*
 * Per-SoC constants this derivation needs, resolved from chip id.
 * `rel_max_power_count` is load-bearing: m1n1 indexes rel_max_powers[i] for
 * every i < perf_state_count, so a perf-state count larger than the table is
 * an out-of-bounds read in the reference implementation and is refused here.
 */
struct ntasi_agx_perf_chip_constants {
    uint32_t chip_id;
    uint32_t min_sram_volt;
    const uint32_t *rel_max_powers;
    uint32_t rel_max_power_count;
};

/* Look up the verified constants for a chip id (0x6020 / 0x6021 / 0x6022). */
enum ntasi_agx_perf_status ntasi_agx_perf_chip_constants(
    uint32_t chip_id, struct ntasi_agx_perf_chip_constants *out);

/*
 * Decode the raw `perf-states` property.
 *
 * `blob_length` must be exactly 8 * count * table_count; anything else is a
 * version or generation mismatch and is refused rather than truncated.
 * Writes count * table_count entries in ADT order (table-major, so entry
 * [t][i] is at index t * count + i).
 */
enum ntasi_agx_perf_status ntasi_agx_perf_states_decode(
    const void *blob, size_t blob_length, uint32_t count, uint32_t table_count,
    struct ntasi_agx_perf_state *out, size_t out_capacity);

/*
 * Decode a raw `cs-perf-states` / `afr-perf-states` property, including its
 * 16-byte {dies, count} header and its trailing per-die min_sram_volt array.
 *
 * Only single-die tables are supported: T6020 is one die, and the extra dies
 * of a T6022-class part would change which min_sram_volt applies. Refused
 * rather than silently taking die 0.
 */
enum ntasi_agx_perf_status ntasi_agx_perf_aux_states_decode(
    const void *blob, size_t blob_length, uint32_t max_states,
    struct ntasi_agx_perf_aux_state *out, size_t out_capacity,
    uint32_t *out_count, uint64_t *out_min_sram_volt);

/*
 * Derive the main AGXHWDataB tables. Reproduces m1n1 initdata.py:519-541.
 *
 * `states` is the decoded array from ntasi_agx_perf_states_decode(), and
 * `base_pstate` is ADT `gpu-perf-base-pstate` (pass
 * NTASI_AGX_PERF_DEFAULT_BASE_PSTATE when the property is absent).
 *
 * Fails closed if the boost-frequency span (max_freq - base_freq) is zero,
 * which would be a division by zero rather than a meaningful ramp.
 */
enum ntasi_agx_perf_status ntasi_agx_perf_main_tables_build(
    const struct ntasi_agx_perf_chip_constants *chip,
    const struct ntasi_agx_perf_state *states, size_t state_count,
    uint32_t count, uint32_t table_count, uint32_t base_pstate,
    struct ntasi_agx_perf_main_tables *out);

/*
 * Derive a cs or afr table. Reproduces m1n1 initdata.py:543-568.
 *
 * Pass `states = NULL, count = 0` for an absent ADT property; the result is
 * the all-zero, max_pstate 0, `present == false` table m1n1 produces, and that
 * is a success.
 *
 * `lane_capacity` is NTASI_AGX_PERF_MAX_STATES for cs and
 * NTASI_AGX_PERF_MAX_AFR_STATES for afr.
 */
enum ntasi_agx_perf_status ntasi_agx_perf_aux_tables_build(
    const struct ntasi_agx_perf_aux_state *states, uint32_t count,
    uint64_t min_sram_volt, uint32_t lane_capacity,
    struct ntasi_agx_perf_aux_tables *out);

/* Human-readable status, for logs. Never NULL. */
const char *ntasi_agx_perf_status_name(enum ntasi_agx_perf_status status);

#endif /* NTASI_AGX_HWDATA_PERF_H */
