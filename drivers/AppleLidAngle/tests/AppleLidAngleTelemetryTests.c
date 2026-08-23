/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

/*
 * The telemetry record has no .c of its own: it is a header, and compiling it
 * here with no WDK in the include path is itself part of the contract -- an
 * offline decoder can only be generated from a header that stands alone.
 */

#include "../AppleLidAngleTelemetry.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct apple_lid_angle_start_telemetry_v1 record_t;

struct field {
    const char *name;
    size_t      offset;
    size_t      size;
};

#define FIELD(_name) \
    { #_name, offsetof(record_t, _name), sizeof(((record_t *)0)->_name) }

static const struct field fields[] = {
    FIELD(samples_received),  FIELD(samples_published),
    FIELD(samples_malformed), FIELD(samples_clamped),
    FIELD(asc_physical),      FIELD(sram_physical),
    FIELD(shared_buffer_dva), FIELD(last_publish_ms),
    FIELD(signature),         FIELD(version),
    FIELD(size),              FIELD(stage),
    FIELD(flags),             FIELD(success_marker),
    FIELD(terminal_status),   FIELD(prepare_status),
    FIELD(boot_status),       FIELD(rtkit_status),
    FIELD(afk_status),        FIELD(vhf_status),
    FIELD(boot_decision),     FIELD(cpu_control),
    FIELD(mbox_i2a_control),  FIELD(mbox_a2i_control),
    FIELD(bootargs_offset),   FIELD(bootargs_length),
    FIELD(endpoints_present), FIELD(endpoints_started),
    FIELD(services_announced), FIELD(las_channel),
    FIELD(scale_numerator),   FIELD(scale_denominator),
    FIELD(scale_offset_centidegrees), FIELD(last_centidegrees),
    FIELD(reserved0),         FIELD(reserved1),
    FIELD(las_endpoint),      FIELD(first_report_kind),
    FIELD(observed_raw_min),  FIELD(observed_raw_max),
    FIELD(last_raw),          FIELD(sensor_state),
    FIELD(reserved2),         FIELD(reserved3),
    /* appended in v2 */
    FIELD(announced_name_count),  FIELD(announced_names_dropped),
    FIELD(announced_names),
};

/*
 * Every byte of the record must belong to a named field.  An implicit padding
 * hole would be uninitialised stack in a REG_BINARY value -- an information
 * leak, and a decoder that silently reads garbage.
 */
static void test_no_implicit_padding(void)
{
    size_t cursor = 0;
    size_t i;

    for (i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        assert(fields[i].offset == cursor);
        cursor += fields[i].size;
    }
    assert(cursor == sizeof(record_t));
}

static void test_byte_level_round_trip(void)
{
    record_t out;
    record_t in;
    unsigned char wire[sizeof(record_t)];

    memset(&out, 0, sizeof(out));
    out.signature = APPLE_LID_ANGLE_TELEMETRY_SIGNATURE;
    out.version = APPLE_LID_ANGLE_TELEMETRY_VERSION;
    out.size = (uint32_t)sizeof(out);
    out.stage = (uint32_t)APPLE_LID_ANGLE_STAGE_FIRST_PUBLISH;
    out.flags = APPLE_LID_ANGLE_FLAG_LAS_SERVICE_SEEN |
                APPLE_LID_ANGLE_FLAG_REPORT_OBSERVED;
    out.success_marker = APPLE_LID_ANGLE_TELEMETRY_SUCCESS_MARKER;
    out.asc_physical = UINT64_C(0x00000002a6400000);
    out.sram_physical = UINT64_C(0x00000002a6c00000);
    out.las_endpoint = 0x24;
    out.las_channel = 0x2000000;
    out.announced_name_count = 2;
    memcpy(out.announced_names[0], "aop-audio", 9);
    memcpy(out.announced_names[1], "las", 3);
    out.observed_raw_min = 3;
    out.observed_raw_max = 131;
    out.scale_numerator = 100;
    out.scale_denominator = 1;

    memcpy(wire, &out, sizeof(wire));
    memcpy(&in, wire, sizeof(in));

    assert(memcmp(&out, &in, sizeof(out)) == 0);
    assert(in.asc_physical == UINT64_C(0x00000002a6400000));
    assert(in.sram_physical == UINT64_C(0x00000002a6c00000));
    assert(in.las_endpoint == 0x24);
    assert(in.observed_raw_max == 131);
    assert(in.announced_name_count == 2);
    assert(memcmp(in.announced_names[0], "aop-audio", 9) == 0);
    /*
     * NUL-padded, not NUL-terminated: byte 9 onward must be zero, and a
     * decoder that treats the slot as a C string only works by accident.
     */
    assert(in.announced_names[0][9] == '\0');
    assert(memcmp(in.announced_names[1], "las", 3) == 0);
    assert(in.announced_names[2][0] == '\0');
}

static void test_constants_decode_to_their_documented_ascii(void)
{
    uint32_t signature = APPLE_LID_ANGLE_TELEMETRY_SIGNATURE;
    uint32_t marker = APPLE_LID_ANGLE_TELEMETRY_SUCCESS_MARKER;
    char text[5];

    text[0] = (char)(signature & 0xffu);
    text[1] = (char)((signature >> 8) & 0xffu);
    text[2] = (char)((signature >> 16) & 0xffu);
    text[3] = (char)((signature >> 24) & 0xffu);
    text[4] = '\0';
    assert(strcmp(text, "ALAT") == 0);

    text[0] = (char)(marker & 0xffu);
    text[1] = (char)((marker >> 8) & 0xffu);
    text[2] = (char)((marker >> 16) & 0xffu);
    text[3] = (char)((marker >> 24) & 0xffu);
    text[4] = '\0';
    assert(strcmp(text, "LIDA") == 0);
}

/*
 * The stage is written with a max(), so it must be monotonic along the
 * driver's own sequence or a later failure would erase the record of an
 * earlier success.
 */
static void test_stage_enum_is_monotonic(void)
{
    assert(APPLE_LID_ANGLE_STAGE_NONE < APPLE_LID_ANGLE_STAGE_DEVICE_ADD);
    assert(APPLE_LID_ANGLE_STAGE_DEVICE_ADD < APPLE_LID_ANGLE_STAGE_RESOURCES_MAPPED);
    assert(APPLE_LID_ANGLE_STAGE_RESOURCES_MAPPED < APPLE_LID_ANGLE_STAGE_BOOT_MEASURED);
    assert(APPLE_LID_ANGLE_STAGE_BOOT_MEASURED < APPLE_LID_ANGLE_STAGE_BOOT_DECIDED);
    assert(APPLE_LID_ANGLE_STAGE_BOOT_DECIDED < APPLE_LID_ANGLE_STAGE_RTKIT_UP);
    assert(APPLE_LID_ANGLE_STAGE_RTKIT_UP < APPLE_LID_ANGLE_STAGE_AFK_STARTED);
    assert(APPLE_LID_ANGLE_STAGE_AFK_STARTED < APPLE_LID_ANGLE_STAGE_SERVICE_SEEN);
    assert(APPLE_LID_ANGLE_STAGE_SERVICE_SEEN < APPLE_LID_ANGLE_STAGE_LAS_BOUND);
    assert(APPLE_LID_ANGLE_STAGE_LAS_BOUND < APPLE_LID_ANGLE_STAGE_VHF_STARTED);
    assert(APPLE_LID_ANGLE_STAGE_VHF_STARTED < APPLE_LID_ANGLE_STAGE_FIRST_REPORT);
    assert(APPLE_LID_ANGLE_STAGE_FIRST_REPORT < APPLE_LID_ANGLE_STAGE_FIRST_PUBLISH);
}

/* Every flag must be a distinct single bit, or a refresh would clear a peer. */
static void test_flags_are_distinct_single_bits(void)
{
    static const uint32_t all[] = {
        APPLE_LID_ANGLE_FLAG_RESOURCES_MAPPED,   APPLE_LID_ANGLE_FLAG_BOOT_ATTACHED,
        APPLE_LID_ANGLE_FLAG_BOOT_COLD,          APPLE_LID_ANGLE_FLAG_BOOT_REFUSED,
        APPLE_LID_ANGLE_FLAG_RTKIT_BOOTED,       APPLE_LID_ANGLE_FLAG_LAS_SERVICE_SEEN,
        APPLE_LID_ANGLE_FLAG_REPORT_OBSERVED,    APPLE_LID_ANGLE_FLAG_REPORT_PUBLISHED,
        APPLE_LID_ANGLE_FLAG_SCALE_OVERRIDDEN,   APPLE_LID_ANGLE_FLAG_CLAMP_OBSERVED,
        APPLE_LID_ANGLE_FLAG_VHF_STARTED,        APPLE_LID_ANGLE_FLAG_MALFORMED_OBSERVED,
    };
    uint32_t seen = 0;
    size_t i;

    for (i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        assert(all[i] != 0);
        assert((all[i] & (all[i] - 1u)) == 0); /* exactly one bit */
        assert((seen & all[i]) == 0);          /* not already used */
        seen |= all[i];
    }

    /* Every sticky flag must be one of the declared flags. */
    assert((APPLE_LID_ANGLE_TELEMETRY_STICKY_FLAGS & ~seen) == 0);
}

/*
 * v2 appended to v1; it did not rearrange it.  Every offset the v1 layout
 * declared must still hold, or a decoder generated from the committed v1
 * layout.json would read the right bytes under the wrong names.
 */
static void test_v2_is_a_pure_append(void)
{
    assert(APPLE_LID_ANGLE_TELEMETRY_VERSION == 2u);
    /* Spot-check the v1 boundary fields, first, last and either side of it. */
    assert(offsetof(record_t, samples_received) == 0u);
    assert(offsetof(record_t, signature) == 64u);
    assert(offsetof(record_t, success_marker) == 84u);
    assert(offsetof(record_t, las_endpoint) == 176u);
    assert(offsetof(record_t, reserved3) == 183u);
    /* v1 ended at 184; v2 begins exactly there. */
    assert(offsetof(record_t, announced_name_count) == 184u);
    assert(sizeof(record_t) == 512u);
    /* The reserves were left alone rather than repurposed. */
    assert(offsetof(record_t, reserved0) == 168u);
    assert(offsetof(record_t, reserved1) == 172u);
}

int main(void)
{
    test_no_implicit_padding();
    test_byte_level_round_trip();
    test_constants_decode_to_their_documented_ascii();
    test_stage_enum_is_monotonic();
    test_flags_are_distinct_single_bits();
    test_v2_is_a_pure_append();
    printf("AppleLidAngleTelemetryTests: PASS\n");
    return 0;
}
