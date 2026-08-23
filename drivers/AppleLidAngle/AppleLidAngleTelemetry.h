/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef APPLE_LID_ANGLE_TELEMETRY_H
#define APPLE_LID_ANGLE_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Structured start telemetry for AppleLidAngle, in the shape established by
 * drivers/AppleSmcGpio/AppleSmcGpioTelemetry.h: a fixed-width REG_BINARY
 * record with a stable magic, an append-only field list, and a _Static_assert
 * on the size AND on every offset a decoder reads.
 *
 * WHERE IT IS WRITTEN.  Under PLUGPLAY_REGKEY_DRIVER -- the driver's own
 * software key -- never PLUGPLAY_REGKEY_DEVICE.  A device-key open failure was
 * once swallowed by a bare `return;` in this tree's AppleDisplay, and the
 * telemetry silently never landed; every failure path in
 * AppleLidAnglePublishTelemetry() is logged instead.
 *
 *   HKLM\SYSTEM\CurrentControlSet\Control\Class
 *       \{4D36E97D-E325-11CE-BFC1-08002BE10318}\<NNNN>
 *       \AppleLidAngleStartTelemetryV1        (REG_BINARY)
 *
 * WHAT IT IS FOR.  Three separate things have never been observed on this
 * machine, and the devnode cannot distinguish them:
 *
 *   1. THE AOP HAS NEVER BEEN TALKED TO FROM WINDOWS.  drivers/AppleAopAudio
 *      is written, cross-compiled and host-tested, and has never executed a
 *      line of its hardware path.  This driver shares its boot decision and
 *      its AFK/EPIC transport, so `boot_decision`, `cpu_control`,
 *      `bootargs_offset` and `bootargs_length` are the first five reads
 *      anyone will ever have taken of that coprocessor under NT.
 *
 *   2. THE "las" SERVICE HAS NEVER BEEN SEEN TO ANNOUNCE ITSELF.  Its
 *      existence rests on Asahi's t602x-die0.dtsi and on aop.rs's name table,
 *      not on any capture from this unit.  `services_announced` and
 *      `las_endpoint`/`las_channel` are what change that: a non-zero endpoint
 *      is a value only the coprocessor can produce.
 *
 *   3. WHICH EPIC SERVICES THIS FIRMWARE ANNOUNCES.  `services_announced`
 *      says the coprocessor is talking; `announced_names` says what it is
 *      offering.  That is the single input deciding whether an AOP bus driver
 *      is worth building (drivers/AppleAopBus/README.md), and it is free to
 *      collect: the driver already parses every announcement to find "las"
 *      and currently discards every name it sees.
 *
 *   4. THE UNIT OF THE ANGLE BYTE IS AN ASSUMPTION.  Asahi publishes the
 *      sensor as IIO_ANGL with RAW and no scale, so nothing upstream states
 *      that the byte is degrees (AppleLidAngleCore.h says so at length).
 *      `observed_raw_min` and `observed_raw_max` settle it in one session:
 *      open the lid to its stop, close it, read the record.  If the span is
 *      roughly 0..130 the byte is degrees; if it is 0..255 it is a fraction of
 *      full scale and `scale_numerator`/`scale_denominator` need changing.
 *
 * THE SUCCESS MARKER.  success_marker is written ONLY once a fakehid report
 * has actually been decoded off the "las" channel.  Its absence is evidence:
 * a record with a zero success_marker is a positive statement that no lid
 * angle sample ever reached this driver, which nothing else can express --
 * the device starts, and serves telemetry, whether or not the AOP answered.
 *
 * REAL STATUS, NOT THE FRAMEWORK'S.  Every NTSTATUS below is stored at the
 * site that produced it.  `boot_status`, `rtkit_status` and `afk_status` are
 * deliberately discarded by their callers -- a dead coprocessor must scope to
 * "no sensor" rather than to a device that fails to start -- so they exist
 * nowhere else.
 */

#define APPLE_LID_ANGLE_TELEMETRY_SIGNATURE UINT32_C(0x54414c41) /* "ALAT" */

/*
 * Version 2.  A version APPENDS fields; it never moves or removes one, and the
 * registry value name stays put so an existing decoder keeps finding the
 * record.  `size` (not the value name) is what says how much is there.
 *
 * v1 -> v2 (2026-08-05) appended the announced-service NAME table.  Every v1
 * offset and every v1 field meaning is unchanged; the record grew from 184 to
 * 512 bytes.  The two `reserved` words were deliberately NOT repurposed --
 * appending is the cleaner move and leaves them for a future need.
 *
 * No v1 record was ever written by hardware, so there is nothing to migrate.
 * The version is bumped anyway because AppleLidAngleTelemetry.layout.json
 * describing v1 is already committed, and a decoder generated from it must be
 * able to tell the two apart rather than silently misreading a longer record.
 */
#define APPLE_LID_ANGLE_TELEMETRY_VERSION 2u
#define APPLE_LID_ANGLE_TELEMETRY_VALUE   L"AppleLidAngleStartTelemetryV1"

/* Written the first time a lid angle sample is decoded. */
#define APPLE_LID_ANGLE_TELEMETRY_SUCCESS_MARKER UINT32_C(0x4144494c) /* "LIDA" */

/*
 * Bring-up stage, monotonically increasing along this driver's own sequence.
 * Because the device deliberately starts even when the coprocessor does not
 * answer, the stage is the only thing that says how far it actually got.
 */
enum apple_lid_angle_stage {
    APPLE_LID_ANGLE_STAGE_NONE = 0,
    APPLE_LID_ANGLE_STAGE_DEVICE_ADD = 1,       /* EvtDeviceAdd ran           */
    APPLE_LID_ANGLE_STAGE_RESOURCES_MAPPED = 2, /* _CRS accepted, MMIO mapped */
    APPLE_LID_ANGLE_STAGE_BOOT_MEASURED = 3,    /* the five reads were taken  */
    APPLE_LID_ANGLE_STAGE_BOOT_DECIDED = 4,     /* ATTACH / COLD chosen       */
    APPLE_LID_ANGLE_STAGE_RTKIT_UP = 5,         /* HELLO/EPMAP completed      */
    APPLE_LID_ANGLE_STAGE_AFK_STARTED = 6,      /* >=1 endpoint reached RUNNING */
    APPLE_LID_ANGLE_STAGE_SERVICE_SEEN = 7,     /* >=1 STD_SERVICE announce   */
    APPLE_LID_ANGLE_STAGE_LAS_BOUND = 8,        /* the "las" announce matched */
    APPLE_LID_ANGLE_STAGE_VHF_STARTED = 9,      /* the HID child exists       */
    APPLE_LID_ANGLE_STAGE_FIRST_REPORT = 10,    /* a fakehid report decoded   */
    APPLE_LID_ANGLE_STAGE_FIRST_PUBLISH = 11,   /* an input report submitted  */
};

/* Which branch ntasi_aop_boot_plan() took.  Mirrors AppleAopBootCore.h. */
enum apple_lid_angle_boot_decision {
    APPLE_LID_ANGLE_BOOT_UNKNOWN = 0,
    APPLE_LID_ANGLE_BOOT_ATTACH = 1,
    APPLE_LID_ANGLE_BOOT_COLD = 2,
    APPLE_LID_ANGLE_BOOT_REFUSE = 3,
    APPLE_LID_ANGLE_BOOT_PROBE_ONLY = 4,
};

/* Sticky flags are statements about history; a refresh must not clear them. */
#define APPLE_LID_ANGLE_FLAG_RESOURCES_MAPPED   UINT32_C(0x00000001)
#define APPLE_LID_ANGLE_FLAG_BOOT_ATTACHED      UINT32_C(0x00000002)
#define APPLE_LID_ANGLE_FLAG_BOOT_COLD          UINT32_C(0x00000004)
#define APPLE_LID_ANGLE_FLAG_BOOT_REFUSED       UINT32_C(0x00000008)
#define APPLE_LID_ANGLE_FLAG_RTKIT_BOOTED       UINT32_C(0x00000010)
#define APPLE_LID_ANGLE_FLAG_LAS_SERVICE_SEEN   UINT32_C(0x00000020) /* sticky */
#define APPLE_LID_ANGLE_FLAG_REPORT_OBSERVED    UINT32_C(0x00000040) /* sticky */
#define APPLE_LID_ANGLE_FLAG_REPORT_PUBLISHED   UINT32_C(0x00000080) /* sticky */
#define APPLE_LID_ANGLE_FLAG_SCALE_OVERRIDDEN   UINT32_C(0x00000100)
#define APPLE_LID_ANGLE_FLAG_CLAMP_OBSERVED     UINT32_C(0x00000200) /* sticky */
#define APPLE_LID_ANGLE_FLAG_VHF_STARTED        UINT32_C(0x00000400)
#define APPLE_LID_ANGLE_FLAG_MALFORMED_OBSERVED UINT32_C(0x00000800) /* sticky */

#define APPLE_LID_ANGLE_TELEMETRY_STICKY_FLAGS         \
    (APPLE_LID_ANGLE_FLAG_LAS_SERVICE_SEEN |           \
     APPLE_LID_ANGLE_FLAG_REPORT_OBSERVED |            \
     APPLE_LID_ANGLE_FLAG_REPORT_PUBLISHED |           \
     APPLE_LID_ANGLE_FLAG_CLAMP_OBSERVED |             \
     APPLE_LID_ANGLE_FLAG_MALFORMED_OBSERVED)

/*
 * 64-bit fields lead so natural alignment inserts no padding anywhere; the
 * 32-bit block follows, then the byte block, then an explicit reserved tail.
 */
struct apple_lid_angle_start_telemetry_v1 {
    uint64_t samples_received;
    uint64_t samples_published;
    uint64_t samples_malformed;
    uint64_t samples_clamped;
    uint64_t asc_physical;       /* _CRS memory[0], the AOP ASC block       */
    uint64_t sram_physical;      /* _CRS memory[1], the AOP SRAM aperture   */
    uint64_t shared_buffer_dva;  /* the DVA acked to AFK GETBUF, 48 bits    */
    uint64_t last_publish_ms;

    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t flags;
    uint32_t success_marker;

    int32_t terminal_status;
    int32_t prepare_status;
    int32_t boot_status;
    int32_t rtkit_status;
    int32_t afk_status;
    int32_t vhf_status;

    uint32_t boot_decision;   /* enum apple_lid_angle_boot_decision         */
    uint32_t cpu_control;     /* ASC + 0x44 as first read                   */
    uint32_t mbox_i2a_control;/* MBOX + 0x114                               */
    uint32_t mbox_a2i_control;/* MBOX + 0x110                               */
    uint32_t bootargs_offset; /* SRAM + 0x22c                               */
    uint32_t bootargs_length; /* SRAM + 0x230                               */

    uint32_t endpoints_present;  /* AFK endpoints RTKit's EPMAP advertised  */
    uint32_t endpoints_started;  /* of those, how many reached RUNNING      */
    uint32_t services_announced; /* STD_SERVICE announcements of any name   */
    uint32_t las_channel;        /* EPICServiceAnnounce.channel for "las"   */

    int32_t scale_numerator;
    int32_t scale_denominator;
    int32_t scale_offset_centidegrees;
    int32_t last_centidegrees;

    uint32_t reserved0;
    uint32_t reserved1;

    uint8_t las_endpoint;      /* RTKit endpoint 0x20..0x2e; 0 = never seen */
    uint8_t first_report_kind; /* payload[0]; nothing upstream reads it     */
    uint8_t observed_raw_min;
    uint8_t observed_raw_max;
    uint8_t last_raw;
    uint8_t sensor_state;      /* enum ntasi_las_sensor_state               */
    uint8_t reserved2;
    uint8_t reserved3;

    /* ---- appended in v2 ------------------------------------------------ */

    uint32_t announced_name_count;   /* populated slots below              */
    uint32_t announced_names_dropped;/* distinct names that did not fit    */
    /*
     * Stored exactly as the wire stores them: at most 20 bytes, NOT
     * NUL-terminated, NUL-padded (aop.rs:105-113 declares `name: [u8; 20]`).
     * A decoder must read each slot as a counted 20-byte field, not as a C
     * string.  16 slots matches NTASI_AOP_BUS_MAX_SERVICES.
     */
    char announced_names[16][20];
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(_field, _offset)              \
    _Static_assert(offsetof(struct apple_lid_angle_start_telemetry_v1,        \
                            _field) == (_offset),                             \
                   "ALAT offset moved: " #_field)

_Static_assert(sizeof(struct apple_lid_angle_start_telemetry_v1) == 512u,
               "ALAT ABI size changed without a version bump");

APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(samples_received, 0u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(samples_published, 8u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(samples_malformed, 16u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(samples_clamped, 24u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(asc_physical, 32u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(sram_physical, 40u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(shared_buffer_dva, 48u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(last_publish_ms, 56u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(signature, 64u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(version, 68u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(size, 72u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(stage, 76u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(flags, 80u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(success_marker, 84u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(terminal_status, 88u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(prepare_status, 92u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(boot_status, 96u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(rtkit_status, 100u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(afk_status, 104u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(vhf_status, 108u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(boot_decision, 112u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(cpu_control, 116u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(mbox_i2a_control, 120u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(mbox_a2i_control, 124u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(bootargs_offset, 128u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(bootargs_length, 132u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(endpoints_present, 136u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(endpoints_started, 140u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(services_announced, 144u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(las_channel, 148u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(scale_numerator, 152u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(scale_denominator, 156u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(scale_offset_centidegrees, 160u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(last_centidegrees, 164u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(reserved0, 168u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(reserved1, 172u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(las_endpoint, 176u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(first_report_kind, 177u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(observed_raw_min, 178u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(observed_raw_max, 179u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(last_raw, 180u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(sensor_state, 181u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(reserved2, 182u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(reserved3, 183u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(announced_name_count, 184u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(announced_names_dropped, 188u);
APPLE_LID_ANGLE_TELEMETRY_ASSERT_OFFSET(announced_names, 192u);
#endif

#endif /* APPLE_LID_ANGLE_TELEMETRY_H */
