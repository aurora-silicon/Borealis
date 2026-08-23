/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_LID_ANGLE_CORE_H
#define NTASI_APPLE_LID_ANGLE_CORE_H

/*
 * Apple AOP lid angle sensor ("las") -- portable, host-testable core.
 *
 * ==========================================================================
 * WHAT THE SENSOR ACTUALLY IS ON J414s
 * ==========================================================================
 * It is NOT on the MTP/DockChannel HID transport that carries the built-in
 * keyboard and trackpad (drivers/AppleMtpHid), and it is NOT on the SPI HID
 * transport (drivers/AppleSpiHid).  Both of those enumerate a fixed, closed
 * set of interfaces and neither set contains anything lid- or hinge-shaped:
 *
 *   AppleMtpProtocol.c:554-557   "multi-touch", "keyboard", "stm", "actuator"
 *
 * The lid angle sensor is an EPIC service published by the **AOP** (Always-On
 * Processor), the same coprocessor that decimates the internal PDM microphone
 * array (drivers/AppleAopAudio).  Evidence, all host-side:
 *
 *   linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd
 *     drivers/iio/common/aop_sensors/aop_las.rs
 *         "Apple AOP lid angle sensor driver", compatible "apple,aop-las",
 *         IIO_ANGL, decodes the sensor value as `message[1] as u32`, and
 *         subscribes with AOP::add_fakehid_listener().
 *     drivers/soc/apple/aop.rs:722-744
 *         register_service() maps the EPIC service announcement name b"las"
 *         to the child device "las".  The other two names it recognises are
 *         b"aop-audio" and b"als".
 *     arch/arm64/boot/dts/apple/t602x-die0.dtsi:442
 *         las { compatible = "apple,t6020-aop-las", "apple,aop-las"; };
 *         a child of aop@2a6c00000.  T6020 is the J414s SoC.
 *
 * So the service has NO reg, NO interrupt and NO ADT node of its own: it is
 * discovered at run time by name, out of an EPIC service announcement, once
 * the AOP's AFK endpoints are running.  There is nothing about it that can be
 * confirmed by reading the device tree -- see README.md, "What remains
 * unproven".
 *
 * ==========================================================================
 * THE WIRE PATH, END TO END
 * ==========================================================================
 *   AOP ASC mailbox  ->  RTKit  ->  AFK endpoint 0x20..0x2e  ->  ring
 *     -> 16-byte queue entry (" POI" / " POA")
 *       -> 0x28-byte EPIC header
 *         -> payload
 *
 * aop.rs:378-381 reads `qeh.size` bytes after the queue-entry header and then
 * splits exactly sizeof(EPICHeader) == 0x28 bytes off the front.  What is left
 * is the `data` slice handed to handle_ipc(), and for
 * category == EPIC_CATEGORY_REPORT / subtype == EPIC_SUBTYPE_FAKEHID_REPORT
 * (0xc4) that same slice is what reaches
 * AopSensorData::process_fakehid_report() and then MessageProcessor::process()
 * (rust/kernel/iio/common/aop_sensors.rs:49-54).
 *
 * aop_las.rs's processor is one line:
 *
 *     fn process(&self, message: &[u8]) -> u32 { message[1] as u32 }
 *
 * Therefore: **the lid angle is the single unsigned byte at offset 1 of the
 * EPIC payload of a fakehid report on the "las" channel.**  Offset 0 is not
 * consumed by Linux at all; this core captures it anyway (see
 * ntasi_las_report.kind) because a byte nobody has ever looked at is exactly
 * the sort of thing one hardware session should record rather than discard.
 *
 * ==========================================================================
 * THE UNIT IS AN ASSUMPTION, AND IT IS ISOLATED HERE ON PURPOSE
 * ==========================================================================
 * Asahi registers the channel as IIO_ANGL with info_mask == IIO_CHAN_INFO_RAW
 * and publishes **no** scale attribute (aop_las.rs:57-62).  Under IIO's own
 * rules a RAW channel with no scale carries no declared unit, so upstream does
 * NOT establish that the byte is degrees.  It establishes only that it is a
 * u8 that tracks the hinge.
 *
 * One byte spanning a hinge that opens to roughly 130 degrees is degrees to a
 * near certainty, and that is the shipped default -- but it is a hypothesis,
 * not a measurement, so the conversion is a *parameterised* affine map that
 * the operator can change from the registry without a rebuild, and the driver
 * records the observed raw range in its telemetry so that one hardware session
 * settles it.  See ntasi_las_scale.
 *
 * No MMIO, no WDK dependency, no allocation.  Everything here is host-tested.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- status ------------------------------------------------------------- */

enum ntasi_las_status {
    NTASI_LAS_OK = 0,
    NTASI_LAS_ERR_ARGUMENT = -1,
    NTASI_LAS_ERR_CAPACITY = -2,
    NTASI_LAS_ERR_MALFORMED = -3,
    NTASI_LAS_ERR_MISMATCH = -4,
    NTASI_LAS_ERR_RANGE = -5,
};

/* -- the EPIC service ---------------------------------------------------- */

/*
 * aop.rs:734.  The announcement name is compared as raw bytes against b"las";
 * it is NOT NUL-terminated in the comparison, because aop.rs computes a
 * name_len from the first NUL inside the fixed 20-byte name field and slices.
 * An announcement of "las0" or "la" is a different service and must not match.
 */
#define NTASI_LAS_SERVICE_NAME     "las"
#define NTASI_LAS_SERVICE_NAME_LEN 3u

bool ntasi_las_service_name_matches(const char *name, size_t length);

/*
 * The EPIC report that carries a sensor sample.  Shared with the AOP audio
 * core's constants (NTASI_AOP_EPIC_CATEGORY_REPORT / _SUBTYPE_FAKEHID_REPORT)
 * but repeated here so this core links standalone in the host tests.
 */
#define NTASI_LAS_EPIC_CATEGORY_REPORT      0x00u
#define NTASI_LAS_EPIC_SUBTYPE_FAKEHID      0xc4u
#define NTASI_LAS_EPIC_SUBTYPE_STD_SERVICE  0xc0u

/* -- the decoded report -------------------------------------------------- */

/*
 * The minimum payload length that can carry an angle.  aop_las.rs indexes
 * message[1] with no bounds check of its own (the Rust slice index panics);
 * this core fails closed instead.
 */
#define NTASI_LAS_MIN_PAYLOAD_LEN 2u

struct ntasi_las_report {
    uint8_t kind;      /* payload[0]. Never consumed upstream; recorded here. */
    uint8_t raw_angle; /* payload[1]. aop_las.rs's entire decode.            */
};

/*
 * Decode a fakehid payload.  `payload` is the EPIC payload *after* the
 * 0x28-byte EPIC header has been removed, exactly as aop.rs:379 splits it.
 * Rejects a NULL buffer and anything shorter than NTASI_LAS_MIN_PAYLOAD_LEN.
 */
int ntasi_las_report_decode(const uint8_t *payload, size_t length,
                            struct ntasi_las_report *out);

/*
 * True when an EPIC header's category/subtype pair names a fakehid sensor
 * report.  Kept separate from the decode so the caller can tell "a report that
 * was not for us" from "a report for us that was malformed".
 */
bool ntasi_las_is_fakehid_report(uint8_t category, uint16_t subtype);

/* -- raw -> angle -------------------------------------------------------- */

/*
 * Centidegrees (1/100 degree) is the transport unit everywhere above this
 * line, because that is what the HID descriptor declares (unit exponent -2).
 * A hinge cannot exceed 360 degrees, so 36000 is the hard ceiling and it is
 * also the HID logical maximum.
 */
#define NTASI_LAS_CENTIDEGREES_PER_DEGREE 100
#define NTASI_LAS_MAX_CENTIDEGREES        36000
#define NTASI_LAS_RAW_MAX                 255u

/*
 * angle_centideg = clamp(0, (raw * numerator) / denominator + offset, 36000)
 *
 * The shipped default is numerator = 100, denominator = 1, offset = 0, i.e.
 * "the byte is whole degrees".  ntasi_las_scale_default() sets it and
 * ntasi_las_scale_is_identity() recognises it, so telemetry can state whether
 * the operator overrode the assumption.
 *
 * NEEDS-HARDWARE: this affine map is the driver's ONE unresolved constant.
 * The whole wire path above and below it is resolved from Asahi's source
 * (linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd: the angle is the u8 at
 * EPIC-payload offset 1, decoded by aop_las.rs's `message[1]` with NO sub-header
 * stripped -- see aop.rs handle_ipc + rust/kernel/iio/common/aop_sensors.rs
 * process_fakehid_report).  What the source does NOT resolve is the byte's
 * UNIT: aop_las.rs registers IIO_ANGL with IIO_CHAN_INFO_RAW and publishes no
 * scale, so upstream states only that the byte tracks the hinge, not that it is
 * degrees.  The full conversion path is implemented (not stubbed); only the
 * numerator/denominator/offset are a hypothesis.  One hardware session settles
 * it without a rebuild: open the lid to its stop and close it, then read
 * apple_lid_angle_start_telemetry_v1.observed_raw_min / observed_raw_max.  A
 * span of roughly 0..130 confirms the shipped "degrees" default; a span of
 * 0..255 means the byte is a fraction of full scale and 18000/255 is the
 * correction, applied through the ScaleNumerator/ScaleDenominator registry
 * values with no code change.
 */
struct ntasi_las_scale {
    int32_t numerator;
    int32_t denominator;
    int32_t offset_centidegrees;
};

void ntasi_las_scale_default(struct ntasi_las_scale *out);
bool ntasi_las_scale_is_identity(const struct ntasi_las_scale *scale);

/*
 * Fail-closed validation of an operator-supplied scale.  Rejects a zero or
 * negative denominator, a negative numerator, and any triple whose image of
 * the full 0..255 input domain cannot be represented -- the arithmetic is done
 * in int64 so it cannot itself overflow, but a scale that saturates the whole
 * domain to one endpoint is a configuration error, not a policy.
 */
int ntasi_las_scale_validate(const struct ntasi_las_scale *scale);

/*
 * Convert.  Always succeeds for a validated scale; the result is clamped into
 * [0, NTASI_LAS_MAX_CENTIDEGREES] and `*out_clamped` says whether clamping
 * actually happened, because a clamp is the signature of a wrong scale.
 */
int ntasi_las_raw_to_centidegrees(const struct ntasi_las_scale *scale, uint8_t raw,
                                  int32_t *out_centidegrees, bool *out_clamped);

/* -- sensor state -------------------------------------------------------- */

/*
 * Mirrors HID_USAGE_SENSORS_SENSOR_STATE_* (hidusage.h:2508-2514) as a 0-based
 * selector index, which is what an HID array field reports.  Kept as its own
 * enum so this core does not include a Windows header.
 */
enum ntasi_las_sensor_state {
    NTASI_LAS_STATE_UNDEFINED = 0,
    NTASI_LAS_STATE_READY = 1,
    NTASI_LAS_STATE_NOT_AVAILABLE = 2,
    NTASI_LAS_STATE_NO_DATA = 3,
    NTASI_LAS_STATE_INITIALIZING = 4,
    NTASI_LAS_STATE_ACCESS_DENIED = 5,
    NTASI_LAS_STATE_ERROR = 6,
};

/* HID_USAGE_SENSORS_SENSOR_EVENT_* (hidusage.h:2515-2520), 0-based. */
enum ntasi_las_sensor_event {
    NTASI_LAS_EVENT_UNKNOWN = 0,
    NTASI_LAS_EVENT_STATE_CHANGED = 1,
    NTASI_LAS_EVENT_PROPERTY_CHANGED = 2,
    NTASI_LAS_EVENT_DATA_UPDATED = 3,
    NTASI_LAS_EVENT_POLL_RESPONSE = 4,
    NTASI_LAS_EVENT_CHANGE_SENSITIVITY = 5,
};

/* HID_USAGE_SENSORS_REPORTING_STATE_* (hidusage.h:2535-2540), 0-based. */
enum ntasi_las_reporting_state {
    NTASI_LAS_REPORTING_NO_EVENTS = 0,
    NTASI_LAS_REPORTING_ALL_EVENTS = 1,
    NTASI_LAS_REPORTING_THRESHOLD_EVENTS = 2,
    NTASI_LAS_REPORTING_WAKE_NO_EVENTS = 3,
    NTASI_LAS_REPORTING_WAKE_ALL_EVENTS = 4,
    NTASI_LAS_REPORTING_WAKE_THRESHOLD_EVENTS = 5,
};

/* HID_USAGE_SENSORS_POWER_STATE_* (hidusage.h:2542-2547), 0-based. */
enum ntasi_las_power_state {
    NTASI_LAS_POWER_UNDEFINED = 0,
    NTASI_LAS_POWER_D0_FULL = 1,
    NTASI_LAS_POWER_D1_LOW = 2,
    NTASI_LAS_POWER_D2_STANDBY = 3,
    NTASI_LAS_POWER_D3_SLEEP = 4,
    NTASI_LAS_POWER_D4_OFF = 5,
};

/*
 * The bounds a caller may configure.  A report interval of 0 means "report
 * every sample the coprocessor sends", which is the natural mode here: the
 * AOP pushes lid-angle reports unsolicited and this driver never polls it.
 */
#define NTASI_LAS_REPORT_INTERVAL_MAX_MS  60000u
#define NTASI_LAS_SENSITIVITY_MAX_CENTI   36000u

/*
 * The sensor's whole publishing policy.  `last_*` fields are the previously
 * *published* sample, not the last one received, so the change filter cannot
 * drift.
 */
struct ntasi_las_sensor {
    struct ntasi_las_scale scale;

    enum ntasi_las_sensor_state    state;
    enum ntasi_las_reporting_state reporting;
    enum ntasi_las_power_state     power;

    uint32_t report_interval_ms;      /* 0 = every sample                    */
    uint32_t change_sensitivity_centi;/* 0 = every change                    */

    bool     have_sample;
    uint8_t  last_raw;
    int32_t  last_centidegrees;
    uint64_t last_publish_ms;

    /* Observations, for telemetry.  Never used to make a decision. */
    uint64_t samples_received;
    uint64_t samples_published;
    uint64_t samples_malformed;
    uint64_t samples_clamped;
    uint8_t  observed_raw_min;
    uint8_t  observed_raw_max;
    bool     observed_any;
};

/*
 * Initialise to the shipped defaults: identity scale, NOT_AVAILABLE, reporting
 * ALL_EVENTS, power D0, no interval, no sensitivity threshold.
 *
 * NOT_AVAILABLE rather than INITIALIZING is deliberate.  Windows treats
 * INITIALIZING as "it will be along shortly"; until the AFK handshake has
 * actually announced a "las" service there is no evidence any such sensor
 * exists on this machine, and saying so is more useful than promising data.
 */
void ntasi_las_sensor_init(struct ntasi_las_sensor *sensor);

/* Transition helpers.  Each rejects an out-of-range selector index. */
int ntasi_las_sensor_set_state(struct ntasi_las_sensor *sensor,
                               enum ntasi_las_sensor_state state);
int ntasi_las_sensor_set_reporting(struct ntasi_las_sensor *sensor, uint32_t selector);
int ntasi_las_sensor_set_power(struct ntasi_las_sensor *sensor, uint32_t selector);
int ntasi_las_sensor_set_report_interval(struct ntasi_las_sensor *sensor,
                                         uint32_t interval_ms);
int ntasi_las_sensor_set_sensitivity(struct ntasi_las_sensor *sensor,
                                     uint32_t sensitivity_centi);
int ntasi_las_sensor_set_scale(struct ntasi_las_sensor *sensor,
                               const struct ntasi_las_scale *scale);

/* What ntasi_las_sensor_ingest() decided to do with a sample. */
struct ntasi_las_sample {
    bool     publish;               /* caller should emit an input report */
    int32_t  centidegrees;
    uint8_t  raw;
    bool     clamped;
    enum ntasi_las_sensor_event event;
};

/*
 * Feed one decoded report plus the current monotonic millisecond clock.
 *
 * Suppression rules.  Every armed rule must pass; they are conjunctive, and
 * clearing one does not bypass another:
 *   1. reporting == NO_EVENTS or power == D4_OFF          -> never publish
 *   2. no previous sample                                 -> always publish
 *   3. |new - last| < change_sensitivity_centi            -> suppress
 *   4. now - last_publish_ms < report_interval_ms         -> suppress
 *
 * Both filters are DISARMED by default (0 means "no threshold" and "no
 * interval"), so out of the box every sample the coprocessor sends is
 * published.  That is the right default for a sensor the AOP already pushes
 * on change: an interval set for slow movement would otherwise delay a lid
 * being slammed shut, and rule 3 does not rescue it -- the two gates are AND,
 * not OR.  An operator who arms both should understand that.
 *
 * Counters are updated whatever the decision, so telemetry can distinguish
 * "the coprocessor stopped sending" from "the filter is eating everything".
 * Returns NTASI_LAS_ERR_ARGUMENT for a NULL argument and passes through the
 * scale conversion's status otherwise.
 */
int ntasi_las_sensor_ingest(struct ntasi_las_sensor *sensor,
                            const struct ntasi_las_report *report, uint64_t now_ms,
                            struct ntasi_las_sample *out);

/* Record a malformed payload without disturbing the change filter. */
void ntasi_las_sensor_note_malformed(struct ntasi_las_sensor *sensor);

/* -- the announced-service name table ------------------------------------ */

/*
 * WHY THIS EXISTS.  The single most useful thing one hardware session can
 * report about the AOP is *which EPIC services this machine's firmware
 * actually announces*.  Counting them (`services_announced`) says the
 * coprocessor is talking; naming them says what it is offering, and that is
 * the input that decides whether an AOP bus driver is worth building at all
 * (drivers/AppleAopBus/README.md).
 *
 * It is free to collect: the driver already parses every announcement in order
 * to find "las", and every name it currently sees is discarded.
 *
 * Names are stored as the wire field stores them -- at most 20 bytes, NOT
 * NUL-terminated, NUL-padded (aop.rs:105-113 declares `name: [u8; 20]`).  A
 * fixed-width table copies straight into the REG_BINARY record without a
 * second encoding to get wrong.
 *
 * Capacity is 16, matching NTASI_AOP_BUS_MAX_SERVICES so the two agree about
 * how many services are conceivable.  `dropped` counts what would not fit, so
 * a table that is too small says so rather than silently truncating the
 * answer.
 */
#define NTASI_LAS_ANNOUNCE_NAME_MAX   20u
#define NTASI_LAS_ANNOUNCE_NAME_SLOTS 16u

struct ntasi_las_name_table {
    char     names[NTASI_LAS_ANNOUNCE_NAME_SLOTS][NTASI_LAS_ANNOUNCE_NAME_MAX];
    uint32_t count;
    uint32_t dropped;
};

void ntasi_las_name_table_init(struct ntasi_las_name_table *table);

/* True when `name` is already in the table.  Comparison is over the wire
 * length, so "las" and "las\0..." are the same name and "la" is not. */
bool ntasi_las_name_table_contains(const struct ntasi_las_name_table *table,
                                   const char *name, size_t length);

/*
 * Record a name if it is not already present.  Returns NTASI_LAS_OK whether it
 * was added or was already there -- a re-announcement is not an error and must
 * not fill the table.  Returns:
 *   ERR_ARGUMENT  a NULL name or table;
 *   ERR_MALFORMED an empty name, or one longer than the 20-byte wire field
 *                 (which cannot have come off the wire);
 *   ERR_CAPACITY  a new name with no free slot -- `dropped` is incremented so
 *                 the shortfall is visible in telemetry.
 */
int ntasi_las_name_table_record(struct ntasi_las_name_table *table, const char *name,
                                size_t length);

#endif /* NTASI_APPLE_LID_ANGLE_CORE_H */
