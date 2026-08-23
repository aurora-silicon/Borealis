/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleDartWirelessHandoffCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_CARVEOUT_BASE UINT64_C(0x10022004000)
#define TEST_DART_BASE UINT64_C(0x594000000)

static uint8_t carveout[NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE];

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-dart-wireless-handoff: FAIL: %s\n", what);
        exit(1);
    }
}

static void write_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void write_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void write_u64le(uint8_t *p, uint64_t v)
{
    write_u32le(p, (uint32_t)(v & 0xffffffffu));
    write_u32le(p + 4, (uint32_t)(v >> 32));
}

/* Build a fully valid carveout for TEST_CARVEOUT_BASE/TEST_DART_BASE, mirroring
 * m1n1's wlan_publish_descriptor(). L1/MSI-L2 page contents are arbitrary
 * (this module only checks their CRC matches what the descriptor claims), so
 * fill them with a distinct non-zero pattern to prove the CRC is load-bearing
 * rather than trivially matching an all-zero buffer. */
static void build_valid_carveout(void)
{
    uint8_t *descriptor = carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET;
    uint32_t crc;
    size_t i;

    memset(carveout, 0, sizeof(carveout));
    for (i = 0; i < NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES; i++)
        carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET + i] = (uint8_t)(i * 3u + 1u);
    for (i = 0; i < NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES; i++)
        carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET + i] =
            (uint8_t)(i * 7u + 2u);

    write_u32le(descriptor + 0, NTASI_DART_WIRELESS_HANDOFF_SIGNATURE);
    write_u16le(descriptor + 4, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_VERSION);
    write_u16le(descriptor + 6, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_STRUCT_SIZE);
    write_u32le(descriptor + 8, NTASI_DART_WIRELESS_HANDOFF_FLAG_INSTALLED);
    write_u16le(descriptor + 12, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_SID);
    write_u16le(descriptor + 14, (uint16_t)NTASI_DART_WIRELESS_HANDOFF_PAGE_SHIFT);
    write_u64le(descriptor + 16, TEST_CARVEOUT_BASE);
    write_u64le(descriptor + 24, NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE);
    write_u64le(descriptor + 32, TEST_CARVEOUT_BASE); /* guest_memory_top, informational */
    write_u64le(descriptor + 40,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_RESERVATION_SIZE);
    write_u64le(descriptor + 48, TEST_DART_BASE);
    write_u64le(descriptor + 56,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET);
    write_u64le(descriptor + 64,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET);
    write_u64le(descriptor + 72,
                TEST_CARVEOUT_BASE + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET);

    crc = ntasi_dart_wireless_handoff_crc32(
        carveout + NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET,
        NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES);
    write_u32le(descriptor + 80, crc);
    crc = ntasi_dart_wireless_handoff_crc32(
        carveout + NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET,
        NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES);
    write_u32le(descriptor + 84, crc);
    write_u32le(descriptor + 88, 0u); /* descriptor_crc32 computed below */
    write_u32le(descriptor + 92, 0u); /* reserved */

    crc = ntasi_dart_wireless_handoff_crc32(
        descriptor, NTASI_DART_WIRELESS_HANDOFF_STRUCT_SIZE);
    write_u32le(descriptor + 88, crc);
}

/*
 * ==========================================================================
 * THE J414s ERR_L1_CRC FALSE POSITIVE, PINNED AS ARITHMETIC (2026-08-05).
 * ==========================================================================
 *
 * MEASURED: every `abg windows debug wireless-dart` snapshot taken on this
 * machine between 2026-08-03 17:49 and 2026-08-05 18:09 -- roughly eighty
 * captures across many boots -- reports
 *
 *     "handoff_failure": "ERR_L1_CRC"
 *     "handoff_detail":  "stored=0xc33a8a10 computed=0x37e16a3c"
 *
 * with those two values BYTE-IDENTICAL every single time, and the snapshot's
 * own verdict text concludes that AppleDart's ReleaseHardware failed to
 * restore the carveout. That conclusion is wrong, and this test is the proof,
 * computed from m1n1's source with no hardware involved.
 *
 *   0xc33a8a10 is CRC32 of a pristine 16 KiB L1 page: m1n1's
 *   wlan_build_tables() (m1n1/src/wireless_handoff.c:499-525) memsets the
 *   whole 64 KiB carveout and then writes exactly ONE L1 entry --
 *   l1[WLAN_MSI_L1_INDEX] with WLAN_MSI_L1_INDEX == 127 -- pointing at the
 *   MSI L2 page at reservation + 0x4000. So the producer and this validator
 *   agree perfectly; the stored digest DID cover the finished table.
 *
 *   0x37e16a3c is CRC32 of that SAME page plus ONE additional entry, L1[16],
 *   holding the PTE for reservation + 0x8000. That entry is written by
 *   AppleDartClientServerStart() (AppleDartClientServer.c:992) when the
 *   provider arms, and by nothing else. L1 index 16 with a 14-bit page shift
 *   is IOVA 0x20000000, and the live client L2 entries sit at index 1537+,
 *   i.e. IOVA 0x21804000 -- the exact partition AppleBcmBluetooth 0.9.0.0
 *   recorded as "DartClientAcquired=1 with partition 0x21804000+0x7f8000".
 *
 * So ERR_L1_CRC on this machine means "AppleDart is running and Bluetooth
 * holds a client", which is the HEALTHY steady state. A diagnostic that
 * reports that as a rejected m1n1 handoff cost a wrong hypothesis on
 * 2026-08-05; these two constants make it impossible to make the same
 * mistake silently again, because a change to m1n1's table layout or to this
 * CRC implementation now fails the build's own test rather than only showing
 * up as a new mystery in a snapshot.
 */
#define J414S_RESERVATION_BASE UINT64_C(0x103ffff0000)
#define J414S_STORED_L1_CRC32 UINT32_C(0xc33a8a10)
#define J414S_ARMED_L1_CRC32 UINT32_C(0x37e16a3c)
#define J414S_STORED_MSI_L2_CRC32 UINT32_C(0x9bb4968a)
#define J414S_MSI_DOORBELL_PAGE UINT64_C(0xffffc000)
#define J414S_MSI_L1_INDEX 127u
#define J414S_MSI_L2_INDEX 2047u
#define J414S_CLIENT_L1_INDEX 16u
#define J414S_PAGE_SHIFT 14u

/* m1n1's wlan_encode_pte(): SP_END(0xfff) at [51:40] | (pa >> 14) at [39:10]
 * | VALID(bit 0). (m1n1/src/wireless_handoff.c:454-459, :79-81.) */
static uint64_t j414s_encode_pte(uint64_t physical)
{
    uint64_t offset = (physical >> J414S_PAGE_SHIFT) & UINT64_C(0x3fffffff);

    return (UINT64_C(0xfff) << 40) | (offset << 10) | UINT64_C(1);
}


static void test_j414s_l1_crc_provenance(void)
{
    static uint8_t page[NTASI_DART_WIRELESS_HANDOFF_PAGE_BYTES];
    uint64_t msi_l1_pte;
    uint64_t client_l1_pte;

    /* 1. The pristine L1 page, exactly as m1n1 leaves it. */
    memset(page, 0, sizeof(page));
    msi_l1_pte = j414s_encode_pte(J414S_RESERVATION_BASE + 0x4000u);
    check(msi_l1_pte == UINT64_C(0x000fff103ffff401),
          "m1n1's L1[127] PTE for this reservation is 0xfff103ffff401");
    write_u64le(page + J414S_MSI_L1_INDEX * 8u, msi_l1_pte);
    check(ntasi_dart_wireless_handoff_crc32(page, sizeof(page)) ==
              J414S_STORED_L1_CRC32,
          "the STORED l1_crc32 0xc33a8a10 is exactly the pristine m1n1 L1 "
          "page: producer and validator agree, so ERR_L1_CRC is not a "
          "handoff-ABI disagreement");

    /* 2. The same page after AppleDartClientServerStart() arms the provider.
     *    One extra entry, and it reproduces the validator's COMPUTED value. */
    client_l1_pte = j414s_encode_pte(J414S_RESERVATION_BASE + 0x8000u);
    check(client_l1_pte == UINT64_C(0x000fff103ffff801),
          "the armed client L1[16] PTE is 0xfff103ffff801, the value every "
          "snapshot reports");
    write_u64le(page + J414S_CLIENT_L1_INDEX * 8u, client_l1_pte);
    check(ntasi_dart_wireless_handoff_crc32(page, sizeof(page)) ==
              J414S_ARMED_L1_CRC32,
          "the COMPUTED l1_crc32 0x37e16a3c is the pristine page plus exactly "
          "the provider's own L1[16]; the delta is AppleDart arming, not "
          "corruption and not a failed ReleaseHardware");

    /* 3. The MSI L2 page validates untouched, which is why only the L1 CRC
     *    ever differs. If this ever fails too, the diagnosis is genuinely
     *    different. */
    memset(page, 0, sizeof(page));
    write_u64le(page + J414S_MSI_L2_INDEX * 8u,
                j414s_encode_pte(J414S_MSI_DOORBELL_PAGE));
    check(ntasi_dart_wireless_handoff_crc32(page, sizeof(page)) ==
              J414S_STORED_MSI_L2_CRC32,
          "the MSI L2 page CRC 0x9bb4968a matches the descriptor, so nothing "
          "mutates it and an msi_l2 mismatch would be a NEW fault");

    /* 4. The client L1 index is a consequence of the window geometry, and the
     *    IOVA it covers is the one Bluetooth was measured to hold. This is the
     *    step that identifies WHICH client dirtied the table. */
    check((UINT64_C(0x20000000) >> 25) == J414S_CLIENT_L1_INDEX,
          "L1[16] is the client window's index (0x20000000 >> 25)");
    check((UINT64_C(0x20000000) + 1537u * 0x4000u) == UINT64_C(0x21804000),
          "client L2 entry 1537 is IOVA 0x21804000 -- AppleBcmBluetooth's "
          "measured DART partition base");
}


int main(void)
{
    struct ntasi_dart_wireless_handoff_descriptor decoded;
    uint8_t saved;
    int status;

    /* CRC32 sanity: known-answer test for the exact m1n1 algorithm
     * (poly 0xedb88320, bit-reversed, no lookup table). */
    check(ntasi_dart_wireless_handoff_crc32((const uint8_t *)"123456789", 9) ==
              0xcbf43926u,
          "CRC32 matches the standard CRC-32/ISO-HDLC check value");

    check(sizeof(struct ntasi_dart_wireless_handoff_descriptor) >= 96,
          "decoded struct is at least the wire size");

    build_valid_carveout();
    status = ntasi_dart_wireless_handoff_validate(
        carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE,
        &decoded);
    check(status == NTASI_DART_WIRELESS_HANDOFF_OK,
          "well-formed descriptor validates");
    check(decoded.reservation_base == TEST_CARVEOUT_BASE &&
              decoded.dart_base == TEST_DART_BASE &&
              decoded.sid == NTASI_DART_WIRELESS_HANDOFF_SID,
          "validated descriptor is returned to the caller");

    /* Argument/geometry rejections. */
    check(ntasi_dart_wireless_handoff_validate(NULL, sizeof(carveout),
                                               TEST_CARVEOUT_BASE,
                                               TEST_DART_BASE, NULL) ==
              NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT,
          "NULL carveout rejected");
    check(ntasi_dart_wireless_handoff_validate(carveout, sizeof(carveout) - 1,
                                               TEST_CARVEOUT_BASE,
                                               TEST_DART_BASE, NULL) ==
              NTASI_DART_WIRELESS_HANDOFF_ERR_ARGUMENT,
          "wrong carveout length rejected");
    check(ntasi_dart_wireless_handoff_validate(
              carveout, sizeof(carveout), TEST_CARVEOUT_BASE + 1u,
              TEST_DART_BASE, NULL) == NTASI_DART_WIRELESS_HANDOFF_ERR_ALIGN,
          "misaligned physical base rejected");

    /* Every field mismatch is reported with its own distinct status, and a
     * corrupted byte is always restored so later cases start clean. */
#define FIELD_CASE(_offset, _corrupt, _expected, _what)                      \
    do {                                                                     \
        saved = carveout[NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET +     \
                         (_offset)];                                        \
        carveout[NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + (_offset)] = \
            (uint8_t)(saved ^ (_corrupt));                                   \
        check(ntasi_dart_wireless_handoff_validate(                          \
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,            \
                  TEST_DART_BASE, NULL) == (_expected),                      \
              (_what));                                                      \
        carveout[NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + (_offset)] = \
            saved;                                                           \
    } while (0)

    FIELD_CASE(0, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_SIGNATURE,
               "bad signature rejected");
    FIELD_CASE(4, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_VERSION,
               "bad version rejected");
    FIELD_CASE(6, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_STRUCT_SIZE,
               "bad structure_size rejected");
    FIELD_CASE(8, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_FLAGS,
               "bad flags rejected");
    FIELD_CASE(12, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_SID,
               "bad sid rejected");
    FIELD_CASE(14, 0xffu, NTASI_DART_WIRELESS_HANDOFF_ERR_PAGE_SHIFT,
               "bad page_shift rejected");
    FIELD_CASE(92, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVED_FIELD,
               "nonzero reserved field rejected");
    FIELD_CASE(16, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_BASE,
               "reservation_base mismatch rejected");
    FIELD_CASE(24, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_RESERVATION_SIZE,
               "reservation_size mismatch rejected");
    FIELD_CASE(56, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_L1_PHYSICAL,
               "l1_physical mismatch rejected");
    FIELD_CASE(64, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_PHYSICAL,
               "msi_l2_physical mismatch rejected");
    FIELD_CASE(72, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_PHYSICAL,
               "descriptor_physical mismatch rejected");
    FIELD_CASE(48, 0x01u, NTASI_DART_WIRELESS_HANDOFF_ERR_DART_BASE,
               "dart_base mismatch (cross-check against the DART register "
               "resource) rejected");
#undef FIELD_CASE

    /* physical_memory_top must cover the whole reservation. */
    {
        uint8_t *field =
            carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + 40;
        uint8_t save[8];

        memcpy(save, field, 8);
        write_u64le(field, TEST_CARVEOUT_BASE);
        check(ntasi_dart_wireless_handoff_validate(
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,
                  TEST_DART_BASE, NULL) ==
                  NTASI_DART_WIRELESS_HANDOFF_ERR_PHYSICAL_TOP,
              "physical_memory_top short of the reservation rejected");
        memcpy(field, save, 8);
    }

    /* CRC rejections: corrupt payload bytes without updating the CRC. */
    saved = carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET];
    carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET] ^= 0xffu;
    check(ntasi_dart_wireless_handoff_validate(
              carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE,
              NULL) == NTASI_DART_WIRELESS_HANDOFF_ERR_L1_CRC,
          "corrupted L1 page fails its CRC");
    carveout[NTASI_DART_WIRELESS_HANDOFF_L1_OFFSET] = saved;

    saved = carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET];
    carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET] ^= 0xffu;
    check(ntasi_dart_wireless_handoff_validate(
              carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE,
              NULL) == NTASI_DART_WIRELESS_HANDOFF_ERR_MSI_L2_CRC,
          "corrupted MSI L2 page fails its CRC");
    carveout[NTASI_DART_WIRELESS_HANDOFF_MSI_L2_OFFSET] = saved;

    /* Corrupting the descriptor CRC field itself must fail, including the
     * degenerate all-zero case (m1n1 never publishes a zero CRC). */
    {
        uint8_t *crc_field =
            carveout + NTASI_DART_WIRELESS_HANDOFF_DESCRIPTOR_OFFSET + 88;
        uint8_t save[4];

        memcpy(save, crc_field, 4);
        write_u32le(crc_field, 0u);
        check(ntasi_dart_wireless_handoff_validate(
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,
                  TEST_DART_BASE, NULL) ==
                  NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC,
              "zero descriptor_crc32 rejected");
        memcpy(crc_field, save, 4);
        crc_field[0] = (uint8_t)(crc_field[0] ^ 0xffu);
        check(ntasi_dart_wireless_handoff_validate(
                  carveout, sizeof(carveout), TEST_CARVEOUT_BASE,
                  TEST_DART_BASE, NULL) ==
                  NTASI_DART_WIRELESS_HANDOFF_ERR_DESCRIPTOR_CRC,
              "corrupted descriptor_crc32 rejected");
        memcpy(crc_field, save, 4);
    }

    /* Final re-check: the untouched buffer still validates, proving every
     * corruption above was fully restored. */
    status = ntasi_dart_wireless_handoff_validate(
        carveout, sizeof(carveout), TEST_CARVEOUT_BASE, TEST_DART_BASE, NULL);
    check(status == NTASI_DART_WIRELESS_HANDOFF_OK,
          "carveout still validates after every corruption case restored its byte");

    test_j414s_l1_crc_provenance();

    printf("apple-dart-wireless-handoff: descriptor ABI v2 validation passed\n");
    return 0;
}
