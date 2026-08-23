/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

/*
 * Host tests for AppleDart's REG_BINARY start-telemetry ABI.
 *
 * The C header already carries _Static_asserts for the size and for every
 * field offset, so a layout change is a BUILD break, not a test failure. What
 * these tests add is the part a _Static_assert cannot check:
 *
 *   - that the byte image at each declared offset really does carry the field
 *     the offline decoder will read there (a round trip through a raw buffer,
 *     not a re-statement of offsetof), and
 *   - that the version-2 client-transport block can express the three
 *     mutually exclusive readings of a client-visible 0xC0000010 that it was
 *     added to separate.
 *
 * The offsets below are written as literals ON PURPOSE. They are a third
 * independent copy -- header _Static_assert, layout JSON, and here -- because
 * this project's repeated failure mode is a single source of offsets that is
 * quietly wrong (the source-level contract, "Verify struct offsets, not headers").
 * Three copies that must agree cannot all drift silently.
 */

#include "../AppleDartTelemetry.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(_condition, _message)                                           \
    do {                                                                      \
        if (!(_condition)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, (_message));       \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static uint32_t
read_u32(const unsigned char *bytes, size_t offset)
{
    uint32_t value = 0;

    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

static uint64_t
read_u64(const unsigned char *bytes, size_t offset)
{
    uint64_t value = 0;

    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

static int32_t
read_i32(const unsigned char *bytes, size_t offset)
{
    int32_t value = 0;

    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

static void
test_abi_constants(void)
{
    CHECK(sizeof(struct apple_dart_start_telemetry_v1) == 216u,
          "APDT record must be 216 bytes");
    CHECK(APPLE_DART_TELEMETRY_SIGNATURE == UINT32_C(0x54445041),
          "signature must spell APDT");
    CHECK(APPLE_DART_TELEMETRY_VERSION == 3u,
          "version 3 is the request-route revision");
    CHECK(APPLE_DART_TELEMETRY_PROVIDER_READY == UINT32_C(0x59444552),
          "success marker must spell REDY");
    CHECK(APPLE_DART_TELEMETRY_DISPATCH_ROUTED == UINT32_C(0x51505344),
          "request-route marker must spell DSPQ");
    CHECK(APPLE_DART_TELEMETRY_FLAG_INTERNAL_IOCTL_ROUTED ==
              UINT32_C(0x00000080),
          "the routing flag must be a NEW bit, not a reused one");
    CHECK((APPLE_DART_TELEMETRY_FLAG_INTERNAL_IOCTL_ROUTED &
           (APPLE_DART_TELEMETRY_FLAG_HIGH_HALVES_PUBLISHED |
            APPLE_DART_TELEMETRY_FLAG_VALUE_RECONSTRUCTED |
            APPLE_DART_TELEMETRY_FLAG_CRS_APERTURE_SEEN |
            APPLE_DART_TELEMETRY_FLAG_INVENTORY_READY |
            APPLE_DART_TELEMETRY_FLAG_HANDOFF_READY |
            APPLE_DART_TELEMETRY_FLAG_DOMAIN_READY |
            APPLE_DART_TELEMETRY_FLAG_HARDWARE_READY)) == 0u,
          "the routing flag must not collide with an existing bit");
}

/*
 * Every field a decoder reads, written through the struct and read back out of
 * the raw bytes at its declared offset. A field that moved would surface here
 * as the WRONG VALUE at the offset the decoder uses, which is the failure the
 * decoder would actually suffer.
 */
static void
test_v1_fields_round_trip_at_frozen_offsets(void)
{
    struct apple_dart_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.dart_base = UINT64_C(0x0000000594000000);
    record.dart_length = UINT64_C(0x4000);
    record.reservation_base = UINT64_C(0x00000008fc000000);
    record.reservation_size = UINT64_C(0x10000);
    record.descriptor_l1_physical = UINT64_C(0x0123456789abcdef);
    record.descriptor_msi_l2_physical = UINT64_C(0xfedcba9876543210);
    record.signature = APPLE_DART_TELEMETRY_SIGNATURE;
    record.version = APPLE_DART_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.stage = APPLE_DART_STAGE_PROVIDER_ARMED;
    record.flags = APPLE_DART_TELEMETRY_FLAG_HARDWARE_READY;
    record.terminal_status = -1073741762; /* 0xC000003E */
    record.resources_status = -1;
    record.acpi_status = -2;
    record.acpi_core_status = -120;
    record.crs_core_status = -121;
    record.aperture_map_status = -3;
    record.carveout_map_status = -4;
    record.handoff_core_status = -13;
    record.domain_core_status = -14;
    record.table_core_status = -15;
    record.provider_status = -5;
    record.acpi_eval_version = 2;
    record.memory_resource_count = 1;
    record.interrupt_resource_count = 0;
    record.descriptor_l1_crc32 = 0xaabbccddu;
    record.descriptor_msi_l2_crc32 = 0x11223344u;
    record.inherited_tcr_sid1 = 0x00000080u;
    record.inherited_ttbr_sid1 = 0x8003f000u;
    record.inherited_protect = 0x00000003u;
    memcpy(bytes, &record, sizeof(bytes));

    CHECK(read_u64(bytes, 0) == record.dart_base, "dart_base at 0");
    CHECK(read_u64(bytes, 8) == record.dart_length, "dart_length at 8");
    CHECK(read_u64(bytes, 16) == record.reservation_base,
          "reservation_base at 16");
    CHECK(read_u64(bytes, 24) == record.reservation_size,
          "reservation_size at 24");
    CHECK(read_u64(bytes, 32) == record.descriptor_l1_physical,
          "descriptor_l1_physical at 32");
    CHECK(read_u64(bytes, 40) == record.descriptor_msi_l2_physical,
          "descriptor_msi_l2_physical at 40");
    CHECK(read_u32(bytes, 48) == APPLE_DART_TELEMETRY_SIGNATURE,
          "signature at 48");
    CHECK(read_u32(bytes, 52) == 3u, "version at 52");
    CHECK(read_u32(bytes, 56) == 216u, "size at 56");
    CHECK(read_u32(bytes, 60) == APPLE_DART_STAGE_PROVIDER_ARMED,
          "stage at 60");
    CHECK(read_u32(bytes, 64) == APPLE_DART_TELEMETRY_FLAG_HARDWARE_READY,
          "flags at 64");
    CHECK(read_i32(bytes, 68) == record.terminal_status,
          "terminal_status at 68");
    CHECK(read_i32(bytes, 72) == record.resources_status,
          "resources_status at 72");
    CHECK(read_i32(bytes, 76) == record.acpi_status, "acpi_status at 76");
    CHECK(read_i32(bytes, 80) == record.acpi_core_status,
          "acpi_core_status at 80");
    CHECK(read_i32(bytes, 84) == record.crs_core_status,
          "crs_core_status at 84");
    CHECK(read_i32(bytes, 88) == record.aperture_map_status,
          "aperture_map_status at 88");
    CHECK(read_i32(bytes, 92) == record.carveout_map_status,
          "carveout_map_status at 92");
    CHECK(read_i32(bytes, 96) == record.handoff_core_status,
          "handoff_core_status at 96");
    CHECK(read_i32(bytes, 100) == record.domain_core_status,
          "domain_core_status at 100");
    CHECK(read_i32(bytes, 104) == record.table_core_status,
          "table_core_status at 104");
    CHECK(read_i32(bytes, 108) == record.provider_status,
          "provider_status at 108");
    CHECK(read_u32(bytes, 112) == record.acpi_eval_version,
          "acpi_eval_version at 112");
    CHECK(read_u32(bytes, 116) == record.memory_resource_count,
          "memory_resource_count at 116");
    CHECK(read_u32(bytes, 120) == record.interrupt_resource_count,
          "interrupt_resource_count at 120");
    CHECK(read_u32(bytes, 124) == record.descriptor_l1_crc32,
          "descriptor_l1_crc32 at 124");
    CHECK(read_u32(bytes, 128) == record.descriptor_msi_l2_crc32,
          "descriptor_msi_l2_crc32 at 128");
    CHECK(read_u32(bytes, 132) == record.inherited_tcr_sid1,
          "inherited_tcr_sid1 at 132");
    CHECK(read_u32(bytes, 136) == record.inherited_ttbr_sid1,
          "inherited_ttbr_sid1 at 136");
    CHECK(read_u32(bytes, 140) == record.inherited_protect,
          "inherited_protect at 140");
}

static void
test_v2_client_fields_round_trip_at_declared_offsets(void)
{
    struct apple_dart_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    /* The real control code: CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x9c1,
     * METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) == 0x00222704. Written as a
     * literal so a change to the function code shows up as a test failure and
     * has to be acknowledged, not absorbed. */
    record.client_expected_ioctl = 0x00222704u;
    record.client_last_ioctl = 0x00222708u;
    record.client_reject_count = 3;
    record.client_ioctl_entries = 4;
    record.client_abi_version = 1;
    record.client_request_size = 64;
    record.client_reply_size = 72;
    record.client_last_opcode = 2;
    record.wifi_rid = 0x100u;
    record.wifi_acquire_status = -64;
    record.wifi_acquire_attempts = 2;
    record.bluetooth_rid = 0x101u;
    record.bluetooth_acquire_status = -60;
    record.bluetooth_acquire_attempts = 1;
    record.provider_ready_marker = APPLE_DART_TELEMETRY_PROVIDER_READY;
    record.reserved2 = 0;
    memcpy(bytes, &record, sizeof(bytes));

    CHECK(read_u32(bytes, 144) == 0x00222704u,
          "client_expected_ioctl at 144");
    CHECK(read_u32(bytes, 148) == 0x00222708u, "client_last_ioctl at 148");
    CHECK(read_u32(bytes, 152) == 3u, "client_reject_count at 152");
    CHECK(read_u32(bytes, 156) == 4u, "client_ioctl_entries at 156");
    CHECK(read_u32(bytes, 160) == 1u, "client_abi_version at 160");
    CHECK(read_u32(bytes, 164) == 64u, "client_request_size at 164");
    CHECK(read_u32(bytes, 168) == 72u, "client_reply_size at 168");
    CHECK(read_u32(bytes, 172) == 2u, "client_last_opcode at 172");
    CHECK(read_u32(bytes, 176) == 0x100u, "wifi_rid at 176");
    CHECK(read_i32(bytes, 180) == -64, "wifi_acquire_status at 180");
    CHECK(read_u32(bytes, 184) == 2u, "wifi_acquire_attempts at 184");
    CHECK(read_u32(bytes, 188) == 0x101u, "bluetooth_rid at 188");
    CHECK(read_i32(bytes, 192) == -60, "bluetooth_acquire_status at 192");
    CHECK(read_u32(bytes, 196) == 1u, "bluetooth_acquire_attempts at 196");
    CHECK(read_u32(bytes, 200) == APPLE_DART_TELEMETRY_PROVIDER_READY,
          "provider_ready_marker at 200");
    CHECK(read_u32(bytes, 204) == 0u, "reserved2 at 204");
}

/*
 * The version-3 request-route block. These two fields are what turn "the
 * handler was never entered" from a symptom into a diagnosis: entries==0 means
 * opposite things depending on whether the queue is a dispatch target at all.
 */
static void
test_v3_route_fields_round_trip_at_declared_offsets(void)
{
    struct apple_dart_start_telemetry_v1 record;
    unsigned char bytes[sizeof(record)];

    memset(&record, 0, sizeof(record));
    record.client_dispatch_marker = APPLE_DART_TELEMETRY_DISPATCH_ROUTED;
    record.client_dispatch_status = -1073741823; /* 0xC0000001 */
    memcpy(bytes, &record, sizeof(bytes));

    CHECK(read_u32(bytes, 208) == APPLE_DART_TELEMETRY_DISPATCH_ROUTED,
          "client_dispatch_marker at 208");
    CHECK(read_i32(bytes, 212) == -1073741823,
          "client_dispatch_status at 212");
}

/*
 * A v2 record is the first 208 bytes of a v3 record. Same property version 2
 * had to hold against version 1, checked the same way.
 */
static void
test_version_three_is_a_pure_append(void)
{
    struct apple_dart_start_telemetry_v1 record;
    unsigned char v3[sizeof(record)];
    unsigned char v2[208];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_DART_TELEMETRY_SIGNATURE;
    record.version = APPLE_DART_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.provider_ready_marker = APPLE_DART_TELEMETRY_PROVIDER_READY;
    record.reserved2 = 0xfeedface;
    record.client_dispatch_marker = APPLE_DART_TELEMETRY_DISPATCH_ROUTED;
    memcpy(v3, &record, sizeof(v3));
    memcpy(v2, v3, sizeof(v2));

    CHECK(read_u32(v2, 48) == APPLE_DART_TELEMETRY_SIGNATURE,
          "a v2-length prefix still finds the signature at 48");
    CHECK(read_u32(v2, 200) == APPLE_DART_TELEMETRY_PROVIDER_READY,
          "the v2 success marker did not move");
    CHECK(read_u32(v2, 204) == 0xfeedfaceu,
          "the last v2 field is still the last thing inside 208 bytes");
    CHECK(offsetof(struct apple_dart_start_telemetry_v1,
                   client_dispatch_marker) == 208u,
          "the v3 block must begin exactly where v2 ended");
}

/*
 * THE regression this whole revision exists for.
 *
 * Measured on J414s 2026-07-31: AppleBcmWifi failed its DART acquire with
 * STATUS_INVALID_DEVICE_REQUEST while ACPI\NTAS0011 reported ProblemCode 0 and
 * DevNodeStatus 0x0180000A, AppleBcmBluetooth was blocked identically on the
 * shared client path, and the provider's own counters were all zero. A version
 * 2 record could not distinguish that from a provider nobody had called yet --
 * the two produce byte-identical records. Version 3 must, because the two have
 * opposite fixes: one is a WDF configuration bug in this driver, the other is
 * a question for the client drivers.
 */
static void
test_a_missing_request_route_is_distinguishable_from_an_idle_one(void)
{
    struct apple_dart_start_telemetry_v1 no_route;
    struct apple_dart_start_telemetry_v1 idle_route;
    struct apple_dart_start_telemetry_v1 refused_route;

    /* The shipped bug: armed provider, healthy devnode, no dispatch target.
     * The configure call was never even made, so the status is zero too. */
    memset(&no_route, 0, sizeof(no_route));
    no_route.terminal_status = 0;
    no_route.stage = APPLE_DART_STAGE_COMPLETE;
    no_route.provider_ready_marker = APPLE_DART_TELEMETRY_PROVIDER_READY;
    no_route.client_expected_ioctl = 0x00222704u;
    no_route.client_ioctl_entries = 0;
    no_route.client_reject_count = 0;

    /* The fixed driver before any client has called. */
    memset(&idle_route, 0, sizeof(idle_route));
    idle_route.terminal_status = 0;
    idle_route.stage = APPLE_DART_STAGE_COMPLETE;
    idle_route.provider_ready_marker = APPLE_DART_TELEMETRY_PROVIDER_READY;
    idle_route.client_expected_ioctl = 0x00222704u;
    idle_route.client_ioctl_entries = 0;
    idle_route.client_reject_count = 0;
    idle_route.flags = APPLE_DART_TELEMETRY_FLAG_INTERNAL_IOCTL_ROUTED;
    idle_route.client_dispatch_marker = APPLE_DART_TELEMETRY_DISPATCH_ROUTED;

    /* A route that was asked for and refused: a third, different bug. */
    memset(&refused_route, 0, sizeof(refused_route));
    refused_route.provider_ready_marker = APPLE_DART_TELEMETRY_PROVIDER_READY;
    refused_route.client_dispatch_marker = 0;
    refused_route.client_dispatch_status = -1073741808; /* 0xC0000010 */

    CHECK(no_route.client_ioctl_entries == idle_route.client_ioctl_entries &&
              no_route.client_reject_count == idle_route.client_reject_count &&
              no_route.provider_ready_marker ==
                  idle_route.provider_ready_marker,
          "the two are identical on every version-2 field, as observed");
    CHECK(no_route.client_dispatch_marker != idle_route.client_dispatch_marker,
          "only the route marker separates a dead provider from an idle one");
    CHECK((idle_route.flags & APPLE_DART_TELEMETRY_FLAG_INTERNAL_IOCTL_ROUTED)
              != 0u &&
              (no_route.flags &
               APPLE_DART_TELEMETRY_FLAG_INTERNAL_IOCTL_ROUTED) == 0u,
          "the flags line alone must already show it");
    CHECK(no_route.client_dispatch_status == 0 &&
              refused_route.client_dispatch_status != 0,
          "'never configured' and 'configure refused' must not look alike");
    CHECK(refused_route.client_dispatch_marker !=
              APPLE_DART_TELEMETRY_DISPATCH_ROUTED,
          "a refused configure must never look routed");
}

/*
 * A v1 record is the first 144 bytes of a v2 record and nothing else moved.
 * This is what lets an existing decoder keep working, and it is the property
 * that makes "append only" more than a comment.
 */
static void
test_version_two_is_a_pure_append(void)
{
    struct apple_dart_start_telemetry_v1 record;
    unsigned char v2[sizeof(record)];
    unsigned char v1[144];

    memset(&record, 0, sizeof(record));
    record.signature = APPLE_DART_TELEMETRY_SIGNATURE;
    record.version = APPLE_DART_TELEMETRY_VERSION;
    record.size = (uint32_t)sizeof(record);
    record.inherited_protect = 0xdeadbeefu;
    record.provider_ready_marker = APPLE_DART_TELEMETRY_PROVIDER_READY;
    memcpy(v2, &record, sizeof(v2));
    memcpy(v1, v2, sizeof(v1));

    CHECK(read_u32(v1, 48) == APPLE_DART_TELEMETRY_SIGNATURE,
          "a v1-length prefix still finds the signature at 48");
    CHECK(read_u32(v1, 140) == 0xdeadbeefu,
          "the last v1 field is still the last thing inside 144 bytes");
    CHECK(offsetof(struct apple_dart_start_telemetry_v1,
                   client_expected_ioctl) == 144u,
          "the v2 block must begin exactly where v1 ended");
}

/*
 * The three readings of a client-visible STATUS_INVALID_DEVICE_REQUEST. They
 * are mutually exclusive and the record must separate them; before version 2
 * all three produced identical evidence from the desktop, which is why the
 * cause was inferred rather than measured.
 */
static void
test_the_three_readings_are_distinguishable(void)
{
    struct apple_dart_start_telemetry_v1 never_dispatched;
    struct apple_dart_start_telemetry_v1 mismatched;
    struct apple_dart_start_telemetry_v1 matched;

    memset(&never_dispatched, 0, sizeof(never_dispatched));
    never_dispatched.client_expected_ioctl = 0x00222704u;
    never_dispatched.provider_ready_marker =
        APPLE_DART_TELEMETRY_PROVIDER_READY;
    /* entries and rejects both zero: the handler never ran. */
    CHECK(never_dispatched.client_ioctl_entries == 0 &&
              never_dispatched.client_reject_count == 0,
          "never-dispatched is entries==0 and rejects==0");
    CHECK(never_dispatched.provider_ready_marker ==
              APPLE_DART_TELEMETRY_PROVIDER_READY,
          "never-dispatched is still distinguishable from never-armed");

    memset(&mismatched, 0, sizeof(mismatched));
    mismatched.client_expected_ioctl = 0x00222704u;
    mismatched.client_last_ioctl = 0x00222708u;
    mismatched.client_ioctl_entries = 1;
    mismatched.client_reject_count = 1;
    CHECK(mismatched.client_last_ioctl != mismatched.client_expected_ioctl &&
              mismatched.client_ioctl_entries != 0,
          "a real mismatch has entries!=0 and the two codes differ");

    memset(&matched, 0, sizeof(matched));
    matched.client_expected_ioctl = 0x00222704u;
    matched.client_last_ioctl = 0x00222704u;
    matched.client_ioctl_entries = 1;
    matched.client_reject_count = 0;
    CHECK(matched.client_last_ioctl == matched.client_expected_ioctl &&
              matched.client_reject_count == 0,
          "a served request has matching codes and no reject");

    /* No two of the three share a signature. */
    CHECK(!(never_dispatched.client_ioctl_entries ==
                mismatched.client_ioctl_entries),
          "never-dispatched and mismatch must not look alike");
    CHECK(mismatched.client_reject_count != matched.client_reject_count,
          "mismatch and served must not look alike");
}

/*
 * An armed provider and an unarmed one must differ in the record even though
 * Windows reports BOTH as a perfectly healthy devnode (ProblemCode 0,
 * DevNodeStatus 0x0180000A). That indistinguishability is the whole reason
 * for an explicit success marker.
 */
static void
test_absence_of_the_success_marker_is_evidence(void)
{
    struct apple_dart_start_telemetry_v1 healthy_but_unarmed;
    struct apple_dart_start_telemetry_v1 armed;

    memset(&healthy_but_unarmed, 0, sizeof(healthy_but_unarmed));
    healthy_but_unarmed.terminal_status = 0; /* STATUS_SUCCESS */
    healthy_but_unarmed.stage = APPLE_DART_STAGE_COMPLETE;

    memset(&armed, 0, sizeof(armed));
    armed.terminal_status = 0;
    armed.stage = APPLE_DART_STAGE_COMPLETE;
    armed.provider_ready_marker = APPLE_DART_TELEMETRY_PROVIDER_READY;

    CHECK(healthy_but_unarmed.terminal_status == armed.terminal_status &&
              healthy_but_unarmed.stage == armed.stage,
          "the two are identical on every pre-v2 field, as observed");
    CHECK(healthy_but_unarmed.provider_ready_marker !=
              armed.provider_ready_marker,
          "only the success marker separates them");
}

int
main(void)
{
    test_abi_constants();
    test_v1_fields_round_trip_at_frozen_offsets();
    test_v2_client_fields_round_trip_at_declared_offsets();
    test_v3_route_fields_round_trip_at_declared_offsets();
    test_version_two_is_a_pure_append();
    test_version_three_is_a_pure_append();
    test_a_missing_request_route_is_distinguishable_from_an_idle_one();
    test_the_three_readings_are_distinguishable();
    test_absence_of_the_success_marker_is_evidence();

    if (failures != 0) {
        printf("AppleDartTelemetryTests: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleDartTelemetryTests: all checks passed\n");
    return 0;
}
