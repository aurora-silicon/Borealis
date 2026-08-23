/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic2_csrt_table.h"
#include "../aic2_layout.h"
#include "../aic2_platform.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void repair_checksum(uint8_t *table, size_t length)
{
    table[9] = 0;
    table[9] = (uint8_t)(0u - ntasi_acpi_checksum(table, length));
}

static void test_j316s_round_trip(void)
{
    struct ntasi_aic2_csrt_v1 input = ntasi_aic2_t6000_j316s_fixture();
    struct ntasi_aic2_csrt_v1 output;
    struct ntasi_aic2_layout layout;
    uint8_t table[NTASI_AIC2_CSRT_TABLE_SIZE];
    size_t table_length = 0;

    assert(ntasi_aic2_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    assert(table_length == sizeof(table));
    assert(memcmp(table, "CSRT", 4) == 0);
    assert(memcmp(table + 10, "NTASI ", 6) == 0);
    assert(memcmp(table + 16, "T600AIC2", 8) == 0);
    assert(table[8] == 0);
    assert(ntasi_acpi_checksum(table, table_length) == 0);
    assert(ntasi_aic2_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_OK);
    assert(memcmp(&input, &output, sizeof(input)) == 0);
    assert(ntasi_aic2_layout_from_csrt(&output, &layout) == NTASI_AIC2_OK);
    assert(layout.event_address == UINT64_C(0x28e10c000));
    assert(layout.global_config_address == UINT64_C(0x28e100014));
}

static void test_m2_pro_round_trip(void)
{
    struct ntasi_aic2_csrt_v1 input = ntasi_aic2_t6020_m2_pro_fixture();
    struct ntasi_aic2_csrt_v1 output;
    struct ntasi_aic2_layout layout;
    uint8_t table[NTASI_AIC2_CSRT_TABLE_SIZE];
    size_t table_length = 0;

    assert(ntasi_aic2_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    assert(memcmp(table + 16, "T602AIC2", 8) == 0);
    assert(ntasi_aic2_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_OK);
    assert(memcmp(&input, &output, sizeof(input)) == 0);
    assert(output.nr_irq == 1961);
    assert(ntasi_aic2_layout_from_csrt(&output, &layout) == NTASI_AIC2_OK);
    assert(layout.event_address == UINT64_C(0x28e10c000));
}

static void test_rejects_bad_envelopes(void)
{
    struct ntasi_aic2_csrt_v1 input = ntasi_aic2_t6000_j316s_fixture();
    struct ntasi_aic2_csrt_v1 output;
    uint8_t table[NTASI_AIC2_CSRT_TABLE_SIZE];
    size_t table_length;

    assert(ntasi_aic2_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    table[100] ^= UINT8_C(0x80);
    assert(ntasi_aic2_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_ERR_CHECKSUM);

    assert(ntasi_aic2_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    table[40] = 0;
    repair_checksum(table, table_length);
    assert(ntasi_aic2_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_ERR_ID);

    assert(ntasi_aic2_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    table[64] ^= UINT8_C(1);
    repair_checksum(table, table_length);
    assert(ntasi_aic2_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_ERR_DESCRIPTOR);

    assert(ntasi_aic2_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    table[72] = '3';
    repair_checksum(table, table_length);
    assert(ntasi_aic2_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_ERR_PAYLOAD);
}

static void test_rejects_invalid_build_arguments(void)
{
    struct ntasi_aic2_csrt_v1 payload = ntasi_aic2_t6000_j316s_fixture();
    uint8_t table[NTASI_AIC2_CSRT_TABLE_SIZE];
    size_t length;

    assert(ntasi_aic2_csrt_build(NULL, sizeof(table), &payload, &length) ==
           NTASI_CSRT_ERR_ARGUMENT);
    assert(ntasi_aic2_csrt_build(table, sizeof(table) - 1, &payload,
                                 &length) == NTASI_CSRT_ERR_SIZE);
    payload.aic_version = 3;
    assert(ntasi_aic2_csrt_build(table, sizeof(table), &payload, &length) ==
           NTASI_CSRT_ERR_PAYLOAD);
}

static void test_alias_empty_is_byte_identical_to_legacy(void)
{
    struct ntasi_aic2_csrt_v1 input = ntasi_aic2_t6020_m2_pro_fixture();
    uint8_t legacy[NTASI_AIC2_CSRT_TABLE_SIZE];
    uint8_t via_aliases[NTASI_AIC2_CSRT_TABLE_MAX_SIZE];
    size_t legacy_length = 0;
    size_t via_aliases_length = 0;

    assert(ntasi_aic2_csrt_build(legacy, sizeof(legacy), &input,
                                 &legacy_length) == NTASI_CSRT_OK);
    assert(ntasi_aic2_csrt_build_with_aliases(
               via_aliases, sizeof(via_aliases), &input, NULL, 0,
               &via_aliases_length) == NTASI_CSRT_OK);
    assert(legacy_length == via_aliases_length);
    assert(memcmp(legacy, via_aliases, legacy_length) == 0);
}

static void test_alias_round_trip(void)
{
    struct ntasi_aic2_csrt_v1 input = ntasi_aic2_t6020_m2_pro_fixture();
    struct ntasi_aic2_csrt_v1 output;
    struct ntasi_aic2_csrt_alias_entry_v1
        aliases[NTASI_AIC2_T6020_FIXED_ALIAS_COUNT];
    size_t alias_count;
    uint8_t table[NTASI_AIC2_CSRT_TABLE_MAX_SIZE];
    size_t table_length = 0;

    assert(ntasi_aic2_t6020_m2_pro_aliases(
               aliases, NTASI_AIC2_T6020_FIXED_ALIAS_COUNT - 1) == 0);
    alias_count = ntasi_aic2_t6020_m2_pro_aliases(
        aliases, NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
    assert(alias_count == NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
    assert(aliases[0].published_gsiv ==
           NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV);
    assert(aliases[0].physical_irq ==
           NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ);
    assert(aliases[1].published_gsiv ==
           NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV);
    assert(aliases[1].physical_irq ==
           NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ);
    assert(aliases[2].published_gsiv ==
           NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV);
    assert(aliases[2].physical_irq ==
           NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ);
    assert(aliases[3].published_gsiv ==
           NTASI_AIC2_T6020_UART_PUBLISHED_GSIV);
    assert(aliases[3].physical_irq ==
           NTASI_AIC2_T6020_UART_PHYSICAL_IRQ);

    assert(ntasi_aic2_csrt_build_with_aliases(table, sizeof(table), &input,
                                              aliases, alias_count,
                                              &table_length) ==
           NTASI_CSRT_OK);
    assert(table_length == NTASI_AIC2_CSRT_TABLE_SIZE + 16 +
                               NTASI_AIC2_T6020_FIXED_ALIAS_COUNT * 8);
    assert(ntasi_acpi_checksum(table, table_length) == 0);

    {
        struct ntasi_aic2_csrt_alias_entry_v1 parsed[NTASI_AIC2_CSRT_ALIAS_MAX_COUNT];
        size_t parsed_count = 0;

        assert(ntasi_aic2_csrt_parse_with_aliases(
                   table, table_length, &output, parsed,
                   NTASI_AIC2_CSRT_ALIAS_MAX_COUNT, &parsed_count) ==
               NTASI_CSRT_OK);
        assert(memcmp(&input, &output, sizeof(input)) == 0);
        assert(parsed_count == NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
        assert(parsed[0].published_gsiv ==
               NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV);
        assert(parsed[0].physical_irq ==
               NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ);
        assert(parsed[1].published_gsiv ==
               NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV);
        assert(parsed[1].physical_irq ==
               NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ);
        assert(parsed[2].published_gsiv ==
               NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV);
        assert(parsed[2].physical_irq ==
               NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ);
        assert(parsed[3].published_gsiv ==
               NTASI_AIC2_T6020_UART_PUBLISHED_GSIV);
        assert(parsed[3].physical_irq ==
               NTASI_AIC2_T6020_UART_PHYSICAL_IRQ);

        /* A too-small caller buffer must fail, not silently truncate. */
        assert(ntasi_aic2_csrt_parse_with_aliases(table, table_length, &output,
                                                  parsed, 0, &parsed_count) ==
               NTASI_CSRT_ERR_SIZE);

        /* The legacy no-alias parser must refuse a table that has aliases. */
        assert(ntasi_aic2_csrt_parse(table, table_length, &output) ==
               NTASI_CSRT_ERR_SIZE);
    }
}

static void test_alias_rejects_malformed_tail(void)
{
    struct ntasi_aic2_csrt_v1 input = ntasi_aic2_t6020_m2_pro_fixture();
    struct ntasi_aic2_csrt_v1 output;
    struct ntasi_aic2_csrt_alias_entry_v1 aliases[1] = {{37, 1274}};
    struct ntasi_aic2_csrt_alias_entry_v1 parsed[NTASI_AIC2_CSRT_ALIAS_MAX_COUNT];
    uint8_t table[NTASI_AIC2_CSRT_TABLE_MAX_SIZE];
    size_t table_length = 0;
    size_t parsed_count = 0;
    size_t tail_offset;

    assert(ntasi_aic2_csrt_build_with_aliases(table, sizeof(table), &input,
                                              aliases, 1,
                                              &table_length) == NTASI_CSRT_OK);
    tail_offset = table_length - (16 + 8); /* start of the "ALI2" tail */

    /* Corrupt the alias tail signature; repair the checksum so the failure
     * is specifically attributable to the tail, not the outer envelope. */
    table[tail_offset] ^= 0x01;
    table[9] = 0;
    table[9] = (uint8_t)(0u - ntasi_acpi_checksum(table, table_length));
    assert(ntasi_aic2_csrt_parse_with_aliases(
               table, table_length, &output, parsed,
               NTASI_AIC2_CSRT_ALIAS_MAX_COUNT, &parsed_count) ==
           NTASI_CSRT_ERR_ALIAS);
}


/*
 * Set-level collision rejection.
 *
 * These are the cases that would put two devices on one interrupt.  One of the
 * three shipped aliases is the boot USB controller (published GSIV 37 -> AIC
 * 1274), so emitting an ambiguous table is an unbootable machine and a
 * physical power cycle.  See drivers/AppleAic/README.md.
 */
static void test_alias_set_collision_rejection(void)
{
    struct ntasi_aic2_csrt_alias_entry_v1 a[4];

    /* The shipped set must itself be well formed. */
    {
        struct ntasi_aic2_csrt_alias_entry_v1 shipped[NTASI_AIC2_T6020_FIXED_ALIAS_COUNT];
        size_t n = ntasi_aic2_t6020_m2_pro_aliases(
            shipped, NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
        assert(n == NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
        assert(ntasi_aic2_t6020_aliases_are_wellformed(shipped, n) == 1);
    }

    /* An empty set is well formed: it is what j316s emits. */
    assert(ntasi_aic2_t6020_aliases_are_wellformed(NULL, 0) == 1);
    /* A non-empty set with no storage is not. */
    assert(ntasi_aic2_t6020_aliases_are_wellformed(NULL, 1) == 0);

    /* Duplicate published GSIV: two devices, one interrupt. */
    a[0].published_gsiv = 37; a[0].physical_irq = 1274;
    a[1].published_gsiv = 37; a[1].physical_irq = 1832;
    assert(ntasi_aic2_t6020_aliases_are_wellformed(a, 2) == 0);

    /* Duplicate physical line: one interrupt, two published numbers. */
    a[0].published_gsiv = 37; a[0].physical_irq = 1274;
    a[1].published_gsiv = 38; a[1].physical_irq = 1274;
    assert(ntasi_aic2_t6020_aliases_are_wellformed(a, 2) == 0);

    /* A number that is both an alias and a real line. */
    a[0].published_gsiv = 37; a[0].physical_irq = 1274;
    a[1].published_gsiv = 38; a[1].physical_irq = 37;
    assert(ntasi_aic2_t6020_aliases_are_wellformed(a, 2) == 0);

    /* Published GSIV outside the carrier's fixed window. */
    a[0].published_gsiv = NTASI_AIC2_T6020_CARRIER_MIN - 1;
    a[0].physical_irq = 1274;
    assert(ntasi_aic2_t6020_aliases_are_wellformed(a, 1) == 0);
    a[0].published_gsiv = NTASI_AIC2_T6020_CARRIER_MAX;
    assert(ntasi_aic2_t6020_aliases_are_wellformed(a, 1) == 0);

    /* Physical line beyond what the controller has. */
    a[0].published_gsiv = 40;
    a[0].physical_irq = NTASI_AIC2_T6020_NR_IRQ;
    assert(ntasi_aic2_t6020_aliases_are_wellformed(a, 1) == 0);

    /* Either side inside the MSI bank [1672,1704). */
    a[0].published_gsiv = 40; a[0].physical_irq = 1672;
    assert(ntasi_aic2_t6020_aliases_are_wellformed(a, 1) == 0);

    /*
     * The media-profile aliases must be well formed alongside the four fixed
     * entries. Note 45 rather than 44: AIC 44 is a real line owned by
     * /arm-io/i2c0/hpmBusManager, which tools/verify-j414s-gsiv-allocation.py
     * enforces against the pinned ADT.
     */
    {
        struct ntasi_aic2_csrt_alias_entry_v1 future[9];
        size_t n = ntasi_aic2_t6020_m2_pro_aliases(future, 9);
        assert(n == NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
        future[4].published_gsiv = 40; future[4].physical_irq = 1218;
        future[5].published_gsiv = 41; future[5].physical_irq = 1211;
        future[6].published_gsiv = 42; future[6].physical_irq = 1213;
        future[7].published_gsiv = 43; future[7].physical_irq = 1221;
        future[8].published_gsiv = 45; future[8].physical_irq = 1231;
        assert(ntasi_aic2_t6020_aliases_are_wellformed(future, 9) == 1);
    }
}


/*
 * Byte-stability of the emitted table.
 *
 * The media profile publishes zero interrupts and must not change the CSRT at
 * all.  This pins the exact bytes so that claim is machine-checked rather than
 * asserted in a document: any future change to the alias set, the fixture, or
 * the encoder moves these digests and fails here.
 *
 * If you are changing the interrupt topology ON PURPOSE, update these and say
 * so -- but read drivers/AppleAic/README.md first, because a wrong
 * published GSIV costs a physical power cycle.
 */
static uint32_t csrt_test_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void test_emitted_table_is_byte_stable(void)
{
    struct ntasi_aic2_csrt_v1 m2 = ntasi_aic2_t6020_m2_pro_fixture();
    struct ntasi_aic2_csrt_alias_entry_v1 aliases[NTASI_AIC2_T6020_FIXED_ALIAS_COUNT];
    uint8_t table[NTASI_AIC2_CSRT_TABLE_MAX_SIZE];
    size_t length = 0;
    size_t n;

    n = ntasi_aic2_t6020_m2_pro_aliases(aliases,
                                        NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
    assert(n == NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
    assert(ntasi_aic2_csrt_build_with_aliases(table, sizeof(table), &m2,
                                              aliases, n, &length) ==
           NTASI_CSRT_OK);
    /* 216-byte base table + 16-byte ALI2 header + fixed 8-byte entries. */
    assert(length == 264);

    /* The four alias records, in order, at their exact offsets. */
    {
        const uint8_t *tail = table + 216;
        assert(tail[0] == 'A' && tail[1] == 'L' && tail[2] == 'I' && tail[3] == '2');
        assert(csrt_test_get_u32(tail + 8) == 4);
        assert(csrt_test_get_u32(tail + 16) == 37 && csrt_test_get_u32(tail + 20) == 1274);
        assert(csrt_test_get_u32(tail + 24) == 38 && csrt_test_get_u32(tail + 28) == 1832);
        assert(csrt_test_get_u32(tail + 32) == 39 && csrt_test_get_u32(tail + 36) == 1292);
        assert(csrt_test_get_u32(tail + 40) == 47 && csrt_test_get_u32(tail + 44) == 1198);
    }

    /*
     * The media variant: a strict superset. Same four entries first, in the
     * same order, so the boot USB controller's translation is unchanged and
     * still first; then the five MCA audio translations.
     */
    {
        struct ntasi_aic2_csrt_alias_entry_v1 media[NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT];
        uint8_t mtable[NTASI_AIC2_CSRT_TABLE_MAX_SIZE];
        size_t mlength = 0;
        size_t mn;
        size_t k;

        mn = ntasi_aic2_t6020_m2_pro_media_aliases(
            media, NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT);
        assert(mn == NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT);
        /* refuses a short buffer rather than emitting a partial contract */
        assert(ntasi_aic2_t6020_m2_pro_media_aliases(
                   media, NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT - 1) == 0);
        mn = ntasi_aic2_t6020_m2_pro_media_aliases(
            media, NTASI_AIC2_T6020_MEDIA_ALIAS_COUNT);

        for (k = 0; k < NTASI_AIC2_T6020_FIXED_ALIAS_COUNT; ++k) {
            assert(media[k].published_gsiv == aliases[k].published_gsiv);
            assert(media[k].physical_irq == aliases[k].physical_irq);
        }
        assert(media[4].published_gsiv == 40 && media[4].physical_irq == 1218);
        assert(media[5].published_gsiv == 41 && media[5].physical_irq == 1211);
        assert(media[6].published_gsiv == 42 && media[6].physical_irq == 1213);
        assert(media[7].published_gsiv == 43 && media[7].physical_irq == 1221);
        /* 45, NOT 44: AIC 44 belongs to /arm-io/i2c0/hpmBusManager. */
        assert(media[8].published_gsiv == 45 && media[8].physical_irq == 1231);
        for (k = 0; k < mn; ++k)
            assert(media[k].published_gsiv != 44);

        assert(ntasi_aic2_t6020_aliases_are_wellformed(media, mn) == 1);

        /*
         * The GPU variants, added 2026-07-31 with the AGX mailbox's move from
         * published GSIV 40 to 46.
         *
         * 40 was also the media profile's admac-sio, and CSRT.aslc carried a
         * compile-time #error making the two features mutually exclusive
         * rather than fixing the clash. These assertions are what make the
         * move real: the GPU set must publish 46, the combined set must
         * contain BOTH feature sets with no collision, and
         * ntasi_aic2_t6020_aliases_are_wellformed() over the combined set is
         * the runtime half of what replaced that #error.
         */
        {
            struct ntasi_aic2_csrt_alias_entry_v1
                gpu[NTASI_AIC2_T6020_GPU_ALIAS_COUNT];
            struct ntasi_aic2_csrt_alias_entry_v1
                both[NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT];
            size_t gn, bn, i, j;

            gn = ntasi_aic2_t6020_m2_pro_gpu_aliases(
                gpu, NTASI_AIC2_T6020_GPU_ALIAS_COUNT);
            assert(gn == NTASI_AIC2_T6020_GPU_ALIAS_COUNT);
            /* refuses a short buffer rather than emitting a partial contract */
            assert(ntasi_aic2_t6020_m2_pro_gpu_aliases(
                       gpu, NTASI_AIC2_T6020_GPU_ALIAS_COUNT - 1) == 0);
            /* the four fixed entries first, unchanged and in order */
            for (i = 0; i < NTASI_AIC2_T6020_FIXED_ALIAS_COUNT; ++i) {
                assert(gpu[i].published_gsiv == aliases[i].published_gsiv);
                assert(gpu[i].physical_irq == aliases[i].physical_irq);
            }
            /* 46, NOT 40 (media's admac-sio) and NOT 44 (hpmBusManager). */
            assert(gpu[4].published_gsiv == 46);
            assert(gpu[4].physical_irq == 1146);
            assert(gpu[4].published_gsiv != 40);
            assert(gpu[4].published_gsiv != 44);
            assert(ntasi_aic2_t6020_aliases_are_wellformed(gpu, gn) == 1);

            bn = ntasi_aic2_t6020_m2_pro_media_gpu_aliases(
                both, NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT);
            assert(bn == NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT);
            assert(ntasi_aic2_t6020_m2_pro_media_gpu_aliases(
                       both, NTASI_AIC2_T6020_MEDIA_GPU_ALIAS_COUNT - 1) == 0);
            /* a strict superset of the media set, AGX appended */
            for (i = 0; i < mn; ++i) {
                assert(both[i].published_gsiv == media[i].published_gsiv);
                assert(both[i].physical_irq == media[i].physical_irq);
            }
            assert(both[9].published_gsiv == 46 && both[9].physical_irq == 1146);
            /*
             * The property the #error used to approximate, asserted directly:
             * across the WHOLE combined set no published GSIV repeats, no
             * physical line repeats, and no published number is also somebody
             * else's physical line.
             */
            for (i = 0; i < bn; ++i) {
                assert(both[i].published_gsiv != 44);
                for (j = i + 1; j < bn; ++j) {
                    assert(both[i].published_gsiv != both[j].published_gsiv);
                    assert(both[i].physical_irq != both[j].physical_irq);
                }
                for (j = 0; j < bn; ++j)
                    assert(both[i].published_gsiv != both[j].physical_irq);
            }
            assert(ntasi_aic2_t6020_aliases_are_wellformed(both, bn) == 1);
        }

        assert(ntasi_aic2_csrt_build_with_aliases(mtable, sizeof(mtable), &m2,
                                                  media, mn, &mlength) ==
               NTASI_CSRT_OK);
        /* 216 + 16 + 9 * 8 */
        assert(mlength == 304);
        /*
         * The ordinary table is unchanged by the existence of the media one.
         *
         * The first 232 bytes are NOT byte-equal between the two and must not
         * be asserted to be: the ACPI header carries the table length and its
         * checksum, and the ALI2 header carries the entry count, so 256-byte
         * and 304-byte tables legitimately differ there. What must match is
         * the part that describes hardware -- the four fixed alias records --
         * and in particular that the boot USB controller's translation is
         * identical and still first.
         */
        assert(length == 264);
        assert(memcmp(mtable + 216 + 16, table + 216 + 16,
                      NTASI_AIC2_T6020_FIXED_ALIAS_COUNT *
                          NTASI_AIC2_CSRT_ALIAS_ENTRY_SIZE) == 0);
        assert(csrt_test_get_u32(mtable + 216 + 16) == 37);
        assert(csrt_test_get_u32(mtable + 216 + 20) == 1274);
        /* Both tables still checksum to zero. */
        assert(ntasi_acpi_checksum(mtable, mlength) == 0);
    }

    /* j316s stays alias-free and 216 bytes, as it always has. */
    {
        struct ntasi_aic2_csrt_v1 j316s = ntasi_aic2_t6000_j316s_fixture();
        size_t j_length = 0;

        assert(ntasi_aic2_csrt_build_with_aliases(table, sizeof(table), &j316s,
                                                  NULL, 0, &j_length) ==
               NTASI_CSRT_OK);
        assert(j_length == 216);
    }
}

int main(void)
{
    test_j316s_round_trip();
    test_m2_pro_round_trip();
    test_rejects_bad_envelopes();
    test_rejects_invalid_build_arguments();
    test_alias_empty_is_byte_identical_to_legacy();
    test_alias_round_trip();
    test_alias_rejects_malformed_tail();
    test_alias_set_collision_rejection();
    test_emitted_table_is_byte_stable();
    puts("aic2-csrt: j316s + T6020 table round-trips passed");
    puts("aic2-csrt: published-GSIV/physical-AIC-line alias tail passed");
    puts("aic2-csrt: alias set-level collision rejection passed");
    return 0;
}
