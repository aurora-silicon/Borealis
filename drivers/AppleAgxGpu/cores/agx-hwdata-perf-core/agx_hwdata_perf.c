/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_hwdata_perf.h"

#include <string.h>

/*
 * m1n1 proxyclient/m1n1/agx/initdata.py:451 -- CHIP_INFO[0x6020].rel_max_powers.
 * Nine entries, which caps perf-state-count at nine for this part: the
 * reference implementation indexes this array with the p-state index directly.
 */
static const uint32_t ntasi_agx_perf_rel_max_powers_t6020[] = {
    0, 19, 26, 36, 48, 63, 79, 91, 100,
};

/*
 * 0x6021 and 0x6022 are the same die family and share the T602x io-mapping
 * table (see agx-hwdata-iomap-core), but their CHIP_INFO entries are NOT
 * present in the local m1n1 checkout -- only 0x8103 and 0x6020 are. Guessing
 * min_sram_volt or a power curve for them would be exactly the kind of
 * unmeasured constant this project refuses, so they fail closed here. J414s is
 * 0x6020; nothing on this machine needs the others.
 */

enum ntasi_agx_perf_status ntasi_agx_perf_chip_constants(
    uint32_t chip_id, struct ntasi_agx_perf_chip_constants *out)
{
    if (out == NULL)
        return NTASI_AGX_PERF_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));
    if (chip_id != 0x6020u)
        return NTASI_AGX_PERF_ERR_CHIP;

    out->chip_id = 0x6020u;
    /* m1n1 initdata.py:406 */
    out->min_sram_volt = 790u;
    out->rel_max_powers = ntasi_agx_perf_rel_max_powers_t6020;
    out->rel_max_power_count =
        (uint32_t)(sizeof(ntasi_agx_perf_rel_max_powers_t6020) /
                   sizeof(ntasi_agx_perf_rel_max_powers_t6020[0]));
    return NTASI_AGX_PERF_OK;
}

static uint32_t ntasi_agx_perf_read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t ntasi_agx_perf_read_u64(const uint8_t *p)
{
    return (uint64_t)ntasi_agx_perf_read_u32(p) |
           ((uint64_t)ntasi_agx_perf_read_u32(p + 4) << 32);
}

enum ntasi_agx_perf_status ntasi_agx_perf_states_decode(
    const void *blob, size_t blob_length, uint32_t count, uint32_t table_count,
    struct ntasi_agx_perf_state *out, size_t out_capacity)
{
    const uint8_t *bytes = (const uint8_t *)blob;
    size_t entries;
    size_t expected;

    if (blob == NULL || out == NULL)
        return NTASI_AGX_PERF_ERR_ARGUMENT;
    if (count == 0u || count > NTASI_AGX_PERF_MAX_STATES)
        return NTASI_AGX_PERF_ERR_COUNT;
    /* table_count indexes the 8 voltage lanes, so it can never exceed them. */
    if (table_count == 0u || table_count > NTASI_AGX_PERF_VOLT_LANES)
        return NTASI_AGX_PERF_ERR_COUNT;

    entries = (size_t)count * (size_t)table_count;
    expected = entries * NTASI_AGX_PERF_STATE_WIRE_SIZE;
    /* kboot_gpu.c:570-572 -- exact length or refuse. */
    if (blob_length != expected)
        return NTASI_AGX_PERF_ERR_LENGTH;
    if (out_capacity < entries)
        return NTASI_AGX_PERF_ERR_LENGTH;

    for (size_t i = 0; i < entries; i++) {
        const uint8_t *entry = bytes + i * NTASI_AGX_PERF_STATE_WIRE_SIZE;

        /* adt.py:148-151 -- freq first, then volt. */
        out[i].freq_hz = ntasi_agx_perf_read_u32(entry);
        out[i].volt = ntasi_agx_perf_read_u32(entry + 4);
    }
    return NTASI_AGX_PERF_OK;
}

enum ntasi_agx_perf_status ntasi_agx_perf_aux_states_decode(
    const void *blob, size_t blob_length, uint32_t max_states,
    struct ntasi_agx_perf_aux_state *out, size_t out_capacity,
    uint32_t *out_count, uint64_t *out_min_sram_volt)
{
    const uint8_t *bytes = (const uint8_t *)blob;
    uint64_t dies;
    uint64_t count;
    size_t expected;

    if (blob == NULL || out == NULL || out_count == NULL ||
        out_min_sram_volt == NULL)
        return NTASI_AGX_PERF_ERR_ARGUMENT;
    if (max_states == 0u || max_states > NTASI_AGX_PERF_MAX_STATES)
        return NTASI_AGX_PERF_ERR_COUNT;
    if (blob_length < NTASI_AGX_PERF_AUX_HEADER_WIRE_SIZE)
        return NTASI_AGX_PERF_ERR_LENGTH;

    dies = ntasi_agx_perf_read_u64(bytes);
    count = ntasi_agx_perf_read_u64(bytes + 8);

    /* Refuse multi-die rather than silently using die 0: the trailing
     * min_sram_volt array is per-die, so "which die" would become a guess. */
    if (dies != 1u)
        return NTASI_AGX_PERF_ERR_DIES;
    if (count == 0u || count > (uint64_t)max_states)
        return NTASI_AGX_PERF_ERR_COUNT;
    if (out_capacity < (size_t)count)
        return NTASI_AGX_PERF_ERR_LENGTH;

    /* adt.py:158-164 -- header, then dies*count entries, then dies u64 floors. */
    expected = NTASI_AGX_PERF_AUX_HEADER_WIRE_SIZE +
               (size_t)count * NTASI_AGX_PERF_AUX_STATE_WIRE_SIZE +
               sizeof(uint64_t);
    if (blob_length != expected)
        return NTASI_AGX_PERF_ERR_LENGTH;

    for (size_t i = 0; i < (size_t)count; i++) {
        const uint8_t *entry = bytes + NTASI_AGX_PERF_AUX_HEADER_WIRE_SIZE +
                               i * NTASI_AGX_PERF_AUX_STATE_WIRE_SIZE;

        /* adt.py:153-156 -- volt FIRST, then freq. Opposite to the 32-bit
         * table decoded above; transposing these is silent corruption. */
        out[i].volt = ntasi_agx_perf_read_u64(entry);
        out[i].freq_hz = ntasi_agx_perf_read_u64(entry + 8);
    }

    *out_count = (uint32_t)count;
    *out_min_sram_volt = ntasi_agx_perf_read_u64(
        bytes + NTASI_AGX_PERF_AUX_HEADER_WIRE_SIZE +
        (size_t)count * NTASI_AGX_PERF_AUX_STATE_WIRE_SIZE);
    return NTASI_AGX_PERF_OK;
}

enum ntasi_agx_perf_status ntasi_agx_perf_main_tables_build(
    const struct ntasi_agx_perf_chip_constants *chip,
    const struct ntasi_agx_perf_state *states, size_t state_count,
    uint32_t count, uint32_t table_count, uint32_t base_pstate,
    struct ntasi_agx_perf_main_tables *out)
{
    uint32_t base_freq;
    uint32_t max_freq;
    double span;

    if (chip == NULL || states == NULL || out == NULL ||
        chip->rel_max_powers == NULL)
        return NTASI_AGX_PERF_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));

    if (count == 0u || count > NTASI_AGX_PERF_MAX_STATES)
        return NTASI_AGX_PERF_ERR_COUNT;
    if (table_count == 0u || table_count > NTASI_AGX_PERF_VOLT_LANES)
        return NTASI_AGX_PERF_ERR_COUNT;
    if (state_count < (size_t)count * (size_t)table_count)
        return NTASI_AGX_PERF_ERR_LENGTH;
    /* m1n1 indexes rel_max_powers[i] for every i < count with no bound check;
     * a shorter table is an out-of-bounds read there and is refused here. */
    if (count > chip->rel_max_power_count)
        return NTASI_AGX_PERF_ERR_COUNT;
    if (base_pstate >= count)
        return NTASI_AGX_PERF_ERR_BASE_PSTATE;

    base_freq = states[base_pstate].freq_hz;
    max_freq = states[count - 1u].freq_hz;
    /* initdata.py:541 divides by (max_freq - base_freq). A zero span is a
     * division by zero, not a flat ramp -- refuse instead of emitting inf. */
    if (max_freq <= base_freq)
        return NTASI_AGX_PERF_ERR_FREQ;
    span = (double)max_freq - (double)base_freq;

    for (uint32_t i = 0; i < count; i++) {
        const struct ntasi_agx_perf_state *ps = &states[i];
        double boost;

        if (ps->freq_hz == 0u)
            return NTASI_AGX_PERF_ERR_FREQ;

        /* initdata.py:527 */
        out->frequencies[i] = ps->freq_hz / 1000000u;

        /* initdata.py:529-531. All 8 lanes seeded with this p-state's own
         * voltage, then lanes 1..table_count-1 replaced from the later
         * tables. Lanes >= table_count deliberately keep the seed value. */
        for (uint32_t lane = 0; lane < NTASI_AGX_PERF_VOLT_LANES; lane++)
            out->voltages[i][lane] = ps->volt;
        for (uint32_t t = 1u; t < table_count; t++)
            out->voltages[i][t] = states[(size_t)count * t + i].volt;

        /* initdata.py:532 -- floor every lane against the per-SoC constant. */
        for (uint32_t lane = 0; lane < NTASI_AGX_PERF_VOLT_LANES; lane++) {
            uint32_t v = out->voltages[i][lane];

            out->voltages_sram[i][lane] =
                (v > chip->min_sram_volt) ? v : chip->min_sram_volt;
        }

        /* initdata.py:538-539 */
        out->unk_9b4[i] = NTASI_AGX_PERF_UNK_9B4_CONSTANT;
        out->rel_max_powers[i] = chip->rel_max_powers[i];

        /* initdata.py:541 -- max(0, int(ratio * 100)). Python's int()
         * truncates toward zero, and every p-state below base_pstate yields a
         * negative ratio that clamps to 0. */
        boost = (((double)ps->freq_hz - (double)base_freq) / span) * 100.0;
        out->rel_boost_freqs[i] = (boost <= 0.0) ? 0u : (uint32_t)boost;
    }

    out->count = count;
    return NTASI_AGX_PERF_OK;
}

enum ntasi_agx_perf_status ntasi_agx_perf_aux_tables_build(
    const struct ntasi_agx_perf_aux_state *states, uint32_t count,
    uint64_t min_sram_volt, uint32_t lane_capacity,
    struct ntasi_agx_perf_aux_tables *out)
{
    uint32_t sram_floor;

    if (out == NULL)
        return NTASI_AGX_PERF_ERR_ARGUMENT;

    memset(out, 0, sizeof(*out));

    if (lane_capacity == 0u || lane_capacity > NTASI_AGX_PERF_MAX_STATES)
        return NTASI_AGX_PERF_ERR_COUNT;

    /* initdata.py:543-546 / :557-560 -- an absent property is the all-zero
     * table with max_pstate 0, and that is a legal boot configuration. */
    if (states == NULL || count == 0u) {
        if (states != NULL || count != 0u)
            return NTASI_AGX_PERF_ERR_ARGUMENT;
        return NTASI_AGX_PERF_OK;
    }

    if (count > lane_capacity)
        return NTASI_AGX_PERF_ERR_COUNT;

    /* initdata.py:551 / :564 -- the floor is the blob's own value, in mV. */
    sram_floor = (uint32_t)(min_sram_volt / 1000u);

    for (uint32_t i = 0; i < count; i++) {
        uint32_t volt;

        if (states[i].freq_hz == 0u)
            return NTASI_AGX_PERF_ERR_FREQ;

        /* initdata.py:548-549 -- note the /1000 on volt, which the main
         * table does NOT apply. */
        out->frequencies[i] = (uint32_t)(states[i].freq_hz / 1000000u);
        volt = (uint32_t)(states[i].volt / 1000u);
        out->voltages[i][0] = volt;
        out->voltages[i][1] = 0u;

        /* initdata.py:551 -- a zero lane stays zero; it is NOT lifted to the
         * floor. Only nonzero voltages are floored. */
        out->voltages_sram[i][0] =
            (volt == 0u) ? 0u : ((volt > sram_floor) ? volt : sram_floor);
        out->voltages_sram[i][1] = 0u;
    }

    out->present = true;
    out->count = count;
    /* initdata.py:547 / :560 */
    out->max_pstate = count - 1u;
    return NTASI_AGX_PERF_OK;
}

const char *ntasi_agx_perf_status_name(enum ntasi_agx_perf_status status)
{
    switch (status) {
    case NTASI_AGX_PERF_OK:
        return "OK";
    case NTASI_AGX_PERF_ERR_ARGUMENT:
        return "ERR_ARGUMENT";
    case NTASI_AGX_PERF_ERR_CHIP:
        return "ERR_CHIP";
    case NTASI_AGX_PERF_ERR_COUNT:
        return "ERR_COUNT";
    case NTASI_AGX_PERF_ERR_LENGTH:
        return "ERR_LENGTH";
    case NTASI_AGX_PERF_ERR_BASE_PSTATE:
        return "ERR_BASE_PSTATE";
    case NTASI_AGX_PERF_ERR_FREQ:
        return "ERR_FREQ";
    case NTASI_AGX_PERF_ERR_DIES:
        return "ERR_DIES";
    }
    return "ERR_UNKNOWN";
}
