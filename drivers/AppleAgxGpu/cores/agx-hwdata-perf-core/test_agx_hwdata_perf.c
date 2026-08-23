/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_hwdata_perf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_checks;

#define CHECK(cond)                                                           \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            exit(1);                                                          \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------------------------ */
/* Wire-format builders. These write bytes the way the ADT does, so the
 * decoders are exercised against a byte stream and not against a struct. */

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)(v & 0xffffffffu));
    put_u32(p + 4, (uint32_t)(v >> 32));
}

/* `perf-states`: {u32 freq; u32 volt} * count * table_count, table-major. */
static size_t build_perf_states_blob(uint8_t *out, const uint32_t *freqs,
                                     const uint32_t *volts, uint32_t count,
                                     uint32_t table_count)
{
    size_t entries = (size_t)count * (size_t)table_count;

    for (size_t i = 0; i < entries; i++) {
        put_u32(out + i * 8, freqs[i]);
        put_u32(out + i * 8 + 4, volts[i]);
    }
    return entries * 8u;
}

/* `cs-/afr-perf-states`: {u64 dies; u64 count} {u64 volt; u64 freq}*count
 * {u64 min_sram_volt}. */
static size_t build_aux_blob(uint8_t *out, uint64_t dies, uint64_t count,
                             const uint64_t *volts, const uint64_t *freqs,
                             uint64_t min_sram_volt)
{
    size_t off = 0;

    put_u64(out + off, dies);
    off += 8;
    put_u64(out + off, count);
    off += 8;
    for (uint64_t i = 0; i < count; i++) {
        put_u64(out + off, volts[i]);
        off += 8;
        put_u64(out + off, freqs[i]);
        off += 8;
    }
    put_u64(out + off, min_sram_volt);
    off += 8;
    return off;
}

/* ------------------------------------------------------------------------ */
/* A plausible T6020 nine-state, two-table main set. The exact values are NOT
 * claimed to be this machine's -- the live capture does not exist yet -- but
 * the SHAPE (9 states, 2 tables) is what the capture tool enforces and what
 * CHIP_INFO[0x6020].rel_max_powers' length implies. */

#define T6020_COUNT 9u
#define T6020_TABLES 2u

static const uint32_t k_freqs[T6020_COUNT * T6020_TABLES] = {
    /* table 0 */
    389000000u, 486000000u, 632000000u, 750000000u, 869000000u,
    1000000000u, 1116000000u, 1278000000u, 1398000000u,
    /* table 1 -- same frequencies, different voltage rail */
    389000000u, 486000000u, 632000000u, 750000000u, 869000000u,
    1000000000u, 1116000000u, 1278000000u, 1398000000u,
};

static const uint32_t k_volts[T6020_COUNT * T6020_TABLES] = {
    /* table 0 */
    600u, 620u, 650u, 680u, 720u, 770u, 820u, 900u, 960u,
    /* table 1 -- deliberately different so lane 1 is distinguishable */
    605u, 625u, 655u, 685u, 725u, 775u, 825u, 905u, 965u,
};

static void decode_main(struct ntasi_agx_perf_state *states)
{
    uint8_t blob[T6020_COUNT * T6020_TABLES * 8];
    size_t len = build_perf_states_blob(blob, k_freqs, k_volts, T6020_COUNT,
                                        T6020_TABLES);

    CHECK(ntasi_agx_perf_states_decode(blob, len, T6020_COUNT, T6020_TABLES,
                                       states,
                                       T6020_COUNT * T6020_TABLES) ==
          NTASI_AGX_PERF_OK);
}

/* ------------------------------------------------------------------------ */

static void test_chip_constants(void)
{
    struct ntasi_agx_perf_chip_constants chip;

    CHECK(ntasi_agx_perf_chip_constants(0x6020u, &chip) == NTASI_AGX_PERF_OK);
    CHECK(chip.chip_id == 0x6020u);
    /* m1n1 initdata.py:406 */
    CHECK(chip.min_sram_volt == 790u);
    /* m1n1 initdata.py:451 -- nine entries, exactly. */
    CHECK(chip.rel_max_power_count == 9u);
    CHECK(chip.rel_max_powers[0] == 0u);
    CHECK(chip.rel_max_powers[1] == 19u);
    CHECK(chip.rel_max_powers[2] == 26u);
    CHECK(chip.rel_max_powers[3] == 36u);
    CHECK(chip.rel_max_powers[4] == 48u);
    CHECK(chip.rel_max_powers[5] == 63u);
    CHECK(chip.rel_max_powers[6] == 79u);
    CHECK(chip.rel_max_powers[7] == 91u);
    CHECK(chip.rel_max_powers[8] == 100u);

    /* Unmeasured chip ids fail closed rather than borrowing T6020's curve. */
    CHECK(ntasi_agx_perf_chip_constants(0x6021u, &chip) ==
          NTASI_AGX_PERF_ERR_CHIP);
    CHECK(ntasi_agx_perf_chip_constants(0x6022u, &chip) ==
          NTASI_AGX_PERF_ERR_CHIP);
    CHECK(ntasi_agx_perf_chip_constants(0x8103u, &chip) ==
          NTASI_AGX_PERF_ERR_CHIP);
    CHECK(ntasi_agx_perf_chip_constants(0u, &chip) == NTASI_AGX_PERF_ERR_CHIP);
    CHECK(ntasi_agx_perf_chip_constants(0x6020u, NULL) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);

    /* A refused lookup must leave nothing usable behind. */
    CHECK(ntasi_agx_perf_chip_constants(0x6021u, &chip) ==
          NTASI_AGX_PERF_ERR_CHIP);
    CHECK(chip.rel_max_powers == NULL);
    CHECK(chip.rel_max_power_count == 0u);
    CHECK(chip.min_sram_volt == 0u);
}

static void test_main_decode_is_freq_then_volt(void)
{
    struct ntasi_agx_perf_state states[T6020_COUNT * T6020_TABLES];

    decode_main(states);

    /* The single most corruptible property of this decoder: the 32-bit entry
     * is freq FIRST. adt.py:148-151. */
    CHECK(states[0].freq_hz == 389000000u);
    CHECK(states[0].volt == 600u);
    CHECK(states[8].freq_hz == 1398000000u);
    CHECK(states[8].volt == 960u);
    /* Table-major: entry [t=1][i=0] lives at index count*1 + 0. */
    CHECK(states[T6020_COUNT + 0u].volt == 605u);
    CHECK(states[T6020_COUNT + 8u].volt == 965u);
}

static void test_main_decode_length_is_exact(void)
{
    uint8_t blob[T6020_COUNT * T6020_TABLES * 8];
    struct ntasi_agx_perf_state states[T6020_COUNT * T6020_TABLES];
    size_t len = build_perf_states_blob(blob, k_freqs, k_volts, T6020_COUNT,
                                        T6020_TABLES);

    /* kboot_gpu.c:570-572 refuses anything but the exact product. Short AND
     * long both fail -- a longer blob means a different ABI, not slack. */
    CHECK(ntasi_agx_perf_states_decode(blob, len - 1u, T6020_COUNT,
                                       T6020_TABLES, states,
                                       T6020_COUNT * T6020_TABLES) ==
          NTASI_AGX_PERF_ERR_LENGTH);
    CHECK(ntasi_agx_perf_states_decode(blob, len + 8u, T6020_COUNT,
                                       T6020_TABLES, states,
                                       T6020_COUNT * T6020_TABLES) ==
          NTASI_AGX_PERF_ERR_LENGTH);
    /* Right length, wrong factorisation of it, is still refused because the
     * counts come from separate ADT properties that must agree. */
    CHECK(ntasi_agx_perf_states_decode(blob, len, 6u, 3u, states,
                                       T6020_COUNT * T6020_TABLES) ==
          NTASI_AGX_PERF_OK);
    CHECK(ntasi_agx_perf_states_decode(blob, len, T6020_COUNT, 1u, states,
                                       T6020_COUNT * T6020_TABLES) ==
          NTASI_AGX_PERF_ERR_LENGTH);

    /* Bounds on the counts themselves. */
    CHECK(ntasi_agx_perf_states_decode(blob, len, 0u, T6020_TABLES, states,
                                       sizeof(states)) ==
          NTASI_AGX_PERF_ERR_COUNT);
    CHECK(ntasi_agx_perf_states_decode(blob, len, 17u, T6020_TABLES, states,
                                       sizeof(states)) ==
          NTASI_AGX_PERF_ERR_COUNT);
    /* table_count > 8 cannot be represented: it indexes the voltage lanes. */
    CHECK(ntasi_agx_perf_states_decode(blob, len, T6020_COUNT, 9u, states,
                                       sizeof(states)) ==
          NTASI_AGX_PERF_ERR_COUNT);
    /* A caller buffer smaller than the decoded entry count is refused before
     * any write, not truncated. */
    CHECK(ntasi_agx_perf_states_decode(blob, len, T6020_COUNT, T6020_TABLES,
                                       states, 5u) ==
          NTASI_AGX_PERF_ERR_LENGTH);
    CHECK(ntasi_agx_perf_states_decode(NULL, len, T6020_COUNT, T6020_TABLES,
                                       states, sizeof(states)) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);
}

static void test_main_tables_frequencies_and_voltages(void)
{
    struct ntasi_agx_perf_chip_constants chip;
    struct ntasi_agx_perf_state states[T6020_COUNT * T6020_TABLES];
    struct ntasi_agx_perf_main_tables tables;

    decode_main(states);
    CHECK(ntasi_agx_perf_chip_constants(0x6020u, &chip) == NTASI_AGX_PERF_OK);
    CHECK(ntasi_agx_perf_main_tables_build(
              &chip, states, T6020_COUNT * T6020_TABLES, T6020_COUNT,
              T6020_TABLES, NTASI_AGX_PERF_DEFAULT_BASE_PSTATE,
              &tables) == NTASI_AGX_PERF_OK);

    CHECK(tables.count == T6020_COUNT);

    /* initdata.py:527 -- Hz to MHz by integer division. */
    CHECK(tables.frequencies[0] == 389u);
    CHECK(tables.frequencies[5] == 1000u);
    CHECK(tables.frequencies[8] == 1398u);
    /* Lanes past the state count stay zero. */
    CHECK(tables.frequencies[9] == 0u);
    CHECK(tables.frequencies[15] == 0u);

    /* ASYMMETRY 2: lane 0 is this state's own voltage, lane 1 comes from
     * table 1, and lanes 2..7 hold a COPY of lane 0 -- not zero. */
    CHECK(tables.voltages[0][0] == 600u);
    CHECK(tables.voltages[0][1] == 605u);
    for (unsigned lane = 2; lane < 8; lane++)
        CHECK(tables.voltages[0][lane] == 600u);
    CHECK(tables.voltages[8][0] == 960u);
    CHECK(tables.voltages[8][1] == 965u);
    CHECK(tables.voltages[8][7] == 960u);

    /* ASYMMETRY 3a: the main table floors against CHIP_INFO's min_sram_volt
     * of 790, so the low p-states are lifted and the high ones are not. */
    CHECK(tables.voltages_sram[0][0] == 790u); /* 600 -> floored */
    CHECK(tables.voltages_sram[0][1] == 790u); /* 605 -> floored */
    CHECK(tables.voltages_sram[0][5] == 790u);
    CHECK(tables.voltages_sram[7][0] == 900u); /* 900 > 790, kept */
    CHECK(tables.voltages_sram[8][0] == 960u);
    CHECK(tables.voltages_sram[8][1] == 965u);
    /* The floor is applied to every one of the eight lanes, including the
     * copied tail. */
    for (unsigned lane = 0; lane < 8; lane++)
        CHECK(tables.voltages_sram[4][lane] == 790u); /* 720/725 both < 790 */

    /* initdata.py:539 -- straight copy of CHIP_INFO's curve. */
    CHECK(tables.rel_max_powers[0] == 0u);
    CHECK(tables.rel_max_powers[4] == 48u);
    CHECK(tables.rel_max_powers[8] == 100u);
    CHECK(tables.rel_max_powers[9] == 0u);

    /* initdata.py:522, :538 */
    for (unsigned i = 0; i < T6020_COUNT; i++)
        CHECK(tables.unk_9b4[i] == 1.02f);
    CHECK(tables.unk_9b4[T6020_COUNT] == 0.0f);
}

static void test_rel_boost_freqs_clamp_and_truncate(void)
{
    struct ntasi_agx_perf_chip_constants chip;
    struct ntasi_agx_perf_state states[T6020_COUNT * T6020_TABLES];
    struct ntasi_agx_perf_main_tables tables;

    decode_main(states);
    CHECK(ntasi_agx_perf_chip_constants(0x6020u, &chip) == NTASI_AGX_PERF_OK);
    CHECK(ntasi_agx_perf_main_tables_build(
              &chip, states, T6020_COUNT * T6020_TABLES, T6020_COUNT,
              T6020_TABLES, NTASI_AGX_PERF_DEFAULT_BASE_PSTATE,
              &tables) == NTASI_AGX_PERF_OK);

    /* base_pstate 3 => base_freq 750 MHz, max_freq 1398 MHz, span 648 MHz.
     * Everything at or below the base clamps to zero (Python's max(0, ...)). */
    CHECK(tables.rel_boost_freqs[0] == 0u);
    CHECK(tables.rel_boost_freqs[1] == 0u);
    CHECK(tables.rel_boost_freqs[2] == 0u);
    CHECK(tables.rel_boost_freqs[3] == 0u);
    /* (869-750)/648*100 = 18.36... -> truncates to 18, not rounds to 18.
     * (1000-750)/648*100 = 38.58... -> 38, which round() would make 39. */
    CHECK(tables.rel_boost_freqs[4] == 18u);
    CHECK(tables.rel_boost_freqs[5] == 38u);
    /* (1116-750)/648*100 = 56.48 -> 56; (1278-750)/648*100 = 81.48 -> 81 */
    CHECK(tables.rel_boost_freqs[6] == 56u);
    CHECK(tables.rel_boost_freqs[7] == 81u);
    /* The top state is the span's own endpoint, so exactly 100. */
    CHECK(tables.rel_boost_freqs[8] == 100u);
    CHECK(tables.rel_boost_freqs[9] == 0u);

    /* base_pstate 0 makes every state a boost above the floor. */
    CHECK(ntasi_agx_perf_main_tables_build(
              &chip, states, T6020_COUNT * T6020_TABLES, T6020_COUNT,
              T6020_TABLES, 0u, &tables) == NTASI_AGX_PERF_OK);
    CHECK(tables.rel_boost_freqs[0] == 0u);
    CHECK(tables.rel_boost_freqs[8] == 100u);
    CHECK(tables.rel_boost_freqs[4] > 0u);
}

static void test_main_tables_fail_closed(void)
{
    struct ntasi_agx_perf_chip_constants chip;
    struct ntasi_agx_perf_state states[T6020_COUNT * T6020_TABLES];
    struct ntasi_agx_perf_main_tables tables;

    decode_main(states);
    CHECK(ntasi_agx_perf_chip_constants(0x6020u, &chip) == NTASI_AGX_PERF_OK);

    /* base_pstate must address a real state; initdata.py would IndexError. */
    CHECK(ntasi_agx_perf_main_tables_build(&chip, states,
                                           T6020_COUNT * T6020_TABLES,
                                           T6020_COUNT, T6020_TABLES,
                                           T6020_COUNT, &tables) ==
          NTASI_AGX_PERF_ERR_BASE_PSTATE);

    /* A count beyond CHIP_INFO's nine-entry rel_max_powers is an
     * out-of-bounds read in the reference implementation. Refuse it. */
    {
        uint32_t freqs[16 * 2];
        uint32_t volts[16 * 2];
        uint8_t blob[16 * 2 * 8];
        struct ntasi_agx_perf_state wide[16 * 2];
        size_t len;

        for (unsigned i = 0; i < 32; i++) {
            freqs[i] = 400000000u + (uint32_t)(i % 16u) * 60000000u;
            volts[i] = 600u + (uint32_t)(i % 16u) * 20u;
        }
        len = build_perf_states_blob(blob, freqs, volts, 16u, 2u);
        CHECK(ntasi_agx_perf_states_decode(blob, len, 16u, 2u, wide, 32u) ==
              NTASI_AGX_PERF_OK);
        CHECK(ntasi_agx_perf_main_tables_build(&chip, wide, 32u, 16u, 2u, 3u,
                                               &tables) ==
              NTASI_AGX_PERF_ERR_COUNT);
    }

    /* A flat table has no boost span; dividing by it is the bug, not the
     * value zero. */
    {
        uint32_t flat_f[2 * 2] = {800000000u, 800000000u, 800000000u,
                                  800000000u};
        uint32_t flat_v[2 * 2] = {700u, 710u, 705u, 715u};
        uint8_t blob[2 * 2 * 8];
        struct ntasi_agx_perf_state flat[4];
        size_t len = build_perf_states_blob(blob, flat_f, flat_v, 2u, 2u);

        CHECK(ntasi_agx_perf_states_decode(blob, len, 2u, 2u, flat, 4u) ==
              NTASI_AGX_PERF_OK);
        CHECK(ntasi_agx_perf_main_tables_build(&chip, flat, 4u, 2u, 2u, 0u,
                                               &tables) ==
              NTASI_AGX_PERF_ERR_FREQ);
    }

    /* A zero frequency inside the table is a malformed capture. */
    {
        struct ntasi_agx_perf_state holed[T6020_COUNT * T6020_TABLES];

        memcpy(holed, states, sizeof(holed));
        holed[2].freq_hz = 0u;
        CHECK(ntasi_agx_perf_main_tables_build(
                  &chip, holed, T6020_COUNT * T6020_TABLES, T6020_COUNT,
                  T6020_TABLES, 3u, &tables) == NTASI_AGX_PERF_ERR_FREQ);
    }

    /* Fewer decoded entries than count*table_count is refused before any
     * read past the end. */
    CHECK(ntasi_agx_perf_main_tables_build(&chip, states, T6020_COUNT,
                                           T6020_COUNT, T6020_TABLES, 3u,
                                           &tables) ==
          NTASI_AGX_PERF_ERR_LENGTH);

    CHECK(ntasi_agx_perf_main_tables_build(NULL, states, 18u, T6020_COUNT,
                                           T6020_TABLES, 3u, &tables) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);
    CHECK(ntasi_agx_perf_main_tables_build(&chip, NULL, 18u, T6020_COUNT,
                                           T6020_TABLES, 3u, &tables) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);
    CHECK(ntasi_agx_perf_main_tables_build(&chip, states, 18u, T6020_COUNT,
                                           T6020_TABLES, 3u, NULL) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);

    /* Every refusal must leave the output fully zeroed -- a caller that
     * ignores the status must not find a half-built table. */
    memset(&tables, 0xa5, sizeof(tables));
    CHECK(ntasi_agx_perf_main_tables_build(&chip, states,
                                           T6020_COUNT * T6020_TABLES,
                                           T6020_COUNT, T6020_TABLES,
                                           T6020_COUNT, &tables) ==
          NTASI_AGX_PERF_ERR_BASE_PSTATE);
    CHECK(tables.count == 0u);
    for (unsigned i = 0; i < NTASI_AGX_PERF_MAX_STATES; i++) {
        CHECK(tables.frequencies[i] == 0u);
        CHECK(tables.rel_max_powers[i] == 0u);
        CHECK(tables.rel_boost_freqs[i] == 0u);
    }
}

static void test_aux_decode_is_volt_then_freq(void)
{
    uint8_t blob[16 + 4 * 16 + 8];
    const uint64_t volts[4] = {500000u, 600000u, 700000u, 800000u};
    const uint64_t freqs[4] = {300000000u, 500000000u, 700000000u,
                               900000000u};
    struct ntasi_agx_perf_aux_state states[4];
    uint32_t count = 0;
    uint64_t floor_uv = 0;
    size_t len = build_aux_blob(blob, 1u, 4u, volts, freqs, 550000u);

    CHECK(len == sizeof(blob));
    CHECK(ntasi_agx_perf_aux_states_decode(blob, len,
                                           NTASI_AGX_PERF_MAX_STATES, states,
                                           4u, &count, &floor_uv) ==
          NTASI_AGX_PERF_OK);
    CHECK(count == 4u);
    CHECK(floor_uv == 550000u);
    /* ASYMMETRY: the 64-bit aux entry is VOLT first, the opposite of the
     * 32-bit main entry decoded above. adt.py:153-156. */
    CHECK(states[0].volt == 500000u);
    CHECK(states[0].freq_hz == 300000000u);
    CHECK(states[3].volt == 800000u);
    CHECK(states[3].freq_hz == 900000000u);
}

static void test_aux_decode_fail_closed(void)
{
    uint8_t blob[16 + 4 * 16 + 8];
    const uint64_t volts[4] = {500000u, 600000u, 700000u, 800000u};
    const uint64_t freqs[4] = {300000000u, 500000000u, 700000000u,
                               900000000u};
    struct ntasi_agx_perf_aux_state states[4];
    uint32_t count = 0;
    uint64_t floor_uv = 0;
    size_t len = build_aux_blob(blob, 1u, 4u, volts, freqs, 550000u);

    CHECK(ntasi_agx_perf_aux_states_decode(blob, len - 1u,
                                           NTASI_AGX_PERF_MAX_STATES, states,
                                           4u, &count, &floor_uv) ==
          NTASI_AGX_PERF_ERR_LENGTH);
    CHECK(ntasi_agx_perf_aux_states_decode(blob, 8u,
                                           NTASI_AGX_PERF_MAX_STATES, states,
                                           4u, &count, &floor_uv) ==
          NTASI_AGX_PERF_ERR_LENGTH);

    /* Multi-die is refused, not silently reduced to die 0 -- min_sram_volt is
     * per-die and picking one would be a guess. */
    {
        uint8_t multi[16 + 8 * 16 + 16];
        const uint64_t v8[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        const uint64_t f8[8] = {1, 2, 3, 4, 5, 6, 7, 8};

        (void)build_aux_blob(multi, 2u, 4u, v8, f8, 550000u);
        CHECK(ntasi_agx_perf_aux_states_decode(multi, sizeof(multi),
                                               NTASI_AGX_PERF_MAX_STATES,
                                               states, 4u, &count,
                                               &floor_uv) ==
              NTASI_AGX_PERF_ERR_DIES);
    }

    /* A count above the caller's declared lane capacity is refused. afr has
     * only eight lanes, so a nine-state afr table is an ABI mismatch. */
    {
        uint8_t nine[16 + 9 * 16 + 8];
        uint64_t v9[9];
        uint64_t f9[9];
        struct ntasi_agx_perf_aux_state wide[9];
        size_t nlen;

        for (unsigned i = 0; i < 9; i++) {
            v9[i] = 500000u + i * 50000u;
            f9[i] = 300000000u + (uint64_t)i * 100000000u;
        }
        nlen = build_aux_blob(nine, 1u, 9u, v9, f9, 550000u);
        CHECK(ntasi_agx_perf_aux_states_decode(
                  nine, nlen, NTASI_AGX_PERF_MAX_AFR_STATES, wide, 9u, &count,
                  &floor_uv) == NTASI_AGX_PERF_ERR_COUNT);
        /* The same bytes are fine when 16 lanes are allowed (the cs case). */
        CHECK(ntasi_agx_perf_aux_states_decode(
                  nine, nlen, NTASI_AGX_PERF_MAX_STATES, wide, 9u, &count,
                  &floor_uv) == NTASI_AGX_PERF_OK);
        CHECK(count == 9u);
    }

    CHECK(ntasi_agx_perf_aux_states_decode(blob, len,
                                           NTASI_AGX_PERF_MAX_STATES, states,
                                           2u, &count, &floor_uv) ==
          NTASI_AGX_PERF_ERR_LENGTH);
    CHECK(ntasi_agx_perf_aux_states_decode(NULL, len,
                                           NTASI_AGX_PERF_MAX_STATES, states,
                                           4u, &count, &floor_uv) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);
    CHECK(ntasi_agx_perf_aux_states_decode(blob, len,
                                           NTASI_AGX_PERF_MAX_STATES, states,
                                           4u, NULL, &floor_uv) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);
}

static void test_aux_tables_units_and_floor(void)
{
    const struct ntasi_agx_perf_aux_state cs[4] = {
        {500000u, 300000000u},
        {600000u, 500000000u},
        {700000u, 700000000u},
        {800000u, 900000000u},
    };
    struct ntasi_agx_perf_aux_tables tables;

    CHECK(ntasi_agx_perf_aux_tables_build(cs, 4u, 550000u,
                                          NTASI_AGX_PERF_MAX_STATES,
                                          &tables) == NTASI_AGX_PERF_OK);
    CHECK(tables.present);
    CHECK(tables.count == 4u);
    /* initdata.py:547 -- max_pstate is count-1, not count. */
    CHECK(tables.max_pstate == 3u);

    CHECK(tables.frequencies[0] == 300u);
    CHECK(tables.frequencies[3] == 900u);
    CHECK(tables.frequencies[4] == 0u);

    /* ASYMMETRY 1: cs/afr voltages are divided by 1000; the main table's are
     * not. 500000 uV -> 500 mV. */
    CHECK(tables.voltages[0][0] == 500u);
    CHECK(tables.voltages[3][0] == 800u);
    /* The second lane of every cs/afr row is always zero. */
    for (unsigned i = 0; i < 4; i++)
        CHECK(tables.voltages[i][1] == 0u);

    /* ASYMMETRY 3b: the floor comes from the blob (550000 uV -> 550 mV), NOT
     * from CHIP_INFO's 790. */
    CHECK(tables.voltages_sram[0][0] == 550u); /* 500 lifted to 550 */
    CHECK(tables.voltages_sram[1][0] == 600u); /* 600 already above */
    CHECK(tables.voltages_sram[3][0] == 800u);
    for (unsigned i = 0; i < 4; i++)
        CHECK(tables.voltages_sram[i][1] == 0u);
    /* Pad lanes stay zero rather than being lifted to the floor. */
    CHECK(tables.voltages_sram[4][0] == 0u);
    CHECK(tables.voltages_sram[15][0] == 0u);
}

static void test_aux_zero_volt_lane_stays_zero(void)
{
    /* initdata.py:551 uses `max(i[0], floor) if i[0] else 0`. A state whose
     * voltage divides down to zero must stay zero, not jump to the floor. */
    const struct ntasi_agx_perf_aux_state cs[2] = {
        {999u, 300000000u},   /* 999 / 1000 == 0 */
        {600000u, 500000000u},
    };
    struct ntasi_agx_perf_aux_tables tables;

    CHECK(ntasi_agx_perf_aux_tables_build(cs, 2u, 550000u,
                                          NTASI_AGX_PERF_MAX_STATES,
                                          &tables) == NTASI_AGX_PERF_OK);
    CHECK(tables.voltages[0][0] == 0u);
    CHECK(tables.voltages_sram[0][0] == 0u);
    CHECK(tables.voltages[1][0] == 600u);
    CHECK(tables.voltages_sram[1][0] == 600u);
}

static void test_aux_absent_is_success(void)
{
    struct ntasi_agx_perf_aux_tables tables;

    /* initdata.py:543-546 -- no cs-perf-states property is a legal boot, not
     * a failure. The result is the all-zero table with max_pstate 0. */
    memset(&tables, 0x5a, sizeof(tables));
    CHECK(ntasi_agx_perf_aux_tables_build(NULL, 0u, 0u,
                                          NTASI_AGX_PERF_MAX_STATES,
                                          &tables) == NTASI_AGX_PERF_OK);
    CHECK(!tables.present);
    CHECK(tables.count == 0u);
    CHECK(tables.max_pstate == 0u);
    for (unsigned i = 0; i < NTASI_AGX_PERF_MAX_STATES; i++) {
        CHECK(tables.frequencies[i] == 0u);
        CHECK(tables.voltages[i][0] == 0u);
        CHECK(tables.voltages[i][1] == 0u);
        CHECK(tables.voltages_sram[i][0] == 0u);
    }

    /* An inconsistent absent/present pair is a caller bug, not a default. */
    CHECK(ntasi_agx_perf_aux_tables_build(NULL, 3u, 0u,
                                          NTASI_AGX_PERF_MAX_STATES,
                                          &tables) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);
}

static void test_aux_tables_fail_closed(void)
{
    const struct ntasi_agx_perf_aux_state afr[3] = {
        {500000u, 300000000u},
        {600000u, 500000000u},
        {700000u, 700000000u},
    };
    struct ntasi_agx_perf_aux_tables tables;

    /* afr is capped at eight lanes even though the struct carries sixteen. */
    CHECK(ntasi_agx_perf_aux_tables_build(afr, 3u, 550000u,
                                          NTASI_AGX_PERF_MAX_AFR_STATES,
                                          &tables) == NTASI_AGX_PERF_OK);
    CHECK(tables.max_pstate == 2u);
    CHECK(tables.frequencies[7] == 0u);

    {
        struct ntasi_agx_perf_aux_state wide[12];

        for (unsigned i = 0; i < 12; i++) {
            wide[i].volt = 500000u + i * 10000u;
            wide[i].freq_hz = 300000000u + (uint64_t)i * 50000000u;
        }
        CHECK(ntasi_agx_perf_aux_tables_build(wide, 12u, 550000u,
                                              NTASI_AGX_PERF_MAX_AFR_STATES,
                                              &tables) ==
              NTASI_AGX_PERF_ERR_COUNT);
        CHECK(!tables.present);
        CHECK(tables.count == 0u);
    }

    {
        struct ntasi_agx_perf_aux_state holed[2] = {
            {500000u, 300000000u},
            {600000u, 0u},
        };

        CHECK(ntasi_agx_perf_aux_tables_build(holed, 2u, 550000u,
                                              NTASI_AGX_PERF_MAX_STATES,
                                              &tables) ==
              NTASI_AGX_PERF_ERR_FREQ);
    }

    CHECK(ntasi_agx_perf_aux_tables_build(afr, 3u, 550000u, 0u, &tables) ==
          NTASI_AGX_PERF_ERR_COUNT);
    CHECK(ntasi_agx_perf_aux_tables_build(afr, 3u, 550000u, 17u, &tables) ==
          NTASI_AGX_PERF_ERR_COUNT);
    CHECK(ntasi_agx_perf_aux_tables_build(afr, 3u, 550000u,
                                          NTASI_AGX_PERF_MAX_STATES, NULL) ==
          NTASI_AGX_PERF_ERR_ARGUMENT);
}

static void test_status_names(void)
{
    CHECK(strcmp(ntasi_agx_perf_status_name(NTASI_AGX_PERF_OK), "OK") == 0);
    CHECK(strcmp(ntasi_agx_perf_status_name(NTASI_AGX_PERF_ERR_DIES),
                 "ERR_DIES") == 0);
    CHECK(strcmp(ntasi_agx_perf_status_name(NTASI_AGX_PERF_ERR_BASE_PSTATE),
                 "ERR_BASE_PSTATE") == 0);
    CHECK(ntasi_agx_perf_status_name((enum ntasi_agx_perf_status)999) != NULL);
}

int main(void)
{
    test_chip_constants();
    test_main_decode_is_freq_then_volt();
    test_main_decode_length_is_exact();
    test_main_tables_frequencies_and_voltages();
    test_rel_boost_freqs_clamp_and_truncate();
    test_main_tables_fail_closed();
    test_aux_decode_is_volt_then_freq();
    test_aux_decode_fail_closed();
    test_aux_tables_units_and_floor();
    test_aux_zero_volt_lane_stays_zero();
    test_aux_absent_is_success();
    test_aux_tables_fail_closed();
    test_status_names();

    printf("agx-hwdata-perf-core: all checks passed (%u assertions)\n",
           g_checks);
    return 0;
}
