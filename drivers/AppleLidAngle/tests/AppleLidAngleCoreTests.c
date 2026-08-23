/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "../AppleLidAngleCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-lid-angle: FAIL: %s\n", what);
        exit(1);
    }
}

/* -- service announcement matching -------------------------------------- */

static void test_service_name(void)
{
    /*
     * aop.rs:734 matches the announce name against b"las" as a byte slice of
     * exactly the length aop.rs:402-406 derived from the first NUL inside the
     * fixed 20-byte name field.  A longer or shorter name is a different
     * service; aop.rs:736 drops it silently and so must we.
     */
    check(ntasi_las_service_name_matches("las", 3), "exact \"las\" matches");
    check(!ntasi_las_service_name_matches("las", 2), "\"la\" does not match");
    check(!ntasi_las_service_name_matches("las0", 4), "\"las0\" does not match");
    check(!ntasi_las_service_name_matches("als", 3), "the ALS service does not match");
    check(!ntasi_las_service_name_matches("aop-audio", 9),
          "the audio service does not match");
    check(!ntasi_las_service_name_matches("LAS", 3), "the match is case sensitive");
    check(!ntasi_las_service_name_matches(NULL, 3), "a NULL name does not match");
    check(!ntasi_las_service_name_matches("", 0), "an empty name does not match");
}

static void test_report_classification(void)
{
    /* aop.rs:398/412: category REPORT (0x00) + subtype FAKEHID (0xc4). */
    check(ntasi_las_is_fakehid_report(0x00, 0xc4), "REPORT/FAKEHID is a sample");
    check(!ntasi_las_is_fakehid_report(0x00, 0xc0),
          "REPORT/STD_SERVICE is an announcement, not a sample");
    check(!ntasi_las_is_fakehid_report(0x20, 0xc4),
          "REPLY/FAKEHID is not a sample");
    check(!ntasi_las_is_fakehid_report(0x10, 0xc4),
          "NOTIFY/FAKEHID is not a sample");
}

/* -- payload decode ------------------------------------------------------ */

static void test_report_decode(void)
{
    struct ntasi_las_report report;
    const uint8_t payload[] = { 0xec, 0x5a, 0x00, 0x11, 0x22 };
    const uint8_t minimal[] = { 0x01, 0xff };
    const uint8_t truncated[] = { 0x01 };

    memset(&report, 0xcd, sizeof(report));
    check(ntasi_las_report_decode(payload, sizeof(payload), &report) == NTASI_LAS_OK,
          "a full payload decodes");
    /*
     * aop_las.rs:22 is the whole upstream decode:
     *     fn process(&self, message: &[u8]) -> u32 { message[1] as u32 }
     * payload[0] is not consumed upstream at all.
     */
    check(report.raw_angle == 0x5a, "the angle is payload[1]");
    check(report.kind == 0xec, "payload[0] is retained as the report kind");

    check(ntasi_las_report_decode(minimal, sizeof(minimal), &report) == NTASI_LAS_OK,
          "a two-byte payload is the minimum and it decodes");
    check(report.raw_angle == 0xff, "0xff decodes as 255");

    check(ntasi_las_report_decode(truncated, sizeof(truncated), &report) ==
              NTASI_LAS_ERR_MALFORMED,
          "a one-byte payload is refused rather than read out of bounds");
    check(ntasi_las_report_decode(payload, 0, &report) == NTASI_LAS_ERR_MALFORMED,
          "an empty payload is refused");
    check(ntasi_las_report_decode(NULL, 4, &report) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL payload is refused");
    check(ntasi_las_report_decode(payload, sizeof(payload), NULL) ==
              NTASI_LAS_ERR_ARGUMENT,
          "a NULL output is refused");
}

/*
 * The single hardware-unresolved constant, pinned as a named contract so it is
 * visible in the suite output alongside the fully-resolved wire path.
 *
 * Provenance verified against Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd:
 *   drivers/soc/apple/aop.rs handle_ipc() splits exactly sizeof(EPICHeader) ==
 *   0x28 bytes off the queue message and hands the remainder ("data") to
 *   process_fakehid_report(); rust/kernel/iio/common/aop_sensors.rs forwards
 *   that slice UNCHANGED to MessageProcessor::process(); aop_las.rs's processor
 *   is `message[1] as u32`.  No sub-header is stripped between the EPIC header
 *   and the angle byte -- so the driver must read EPIC-payload[1] directly and
 *   must never skip an inner header.  aop_las.rs registers IIO_ANGL with
 *   IIO_CHAN_INFO_RAW and no scale, so the byte's UNIT is the only thing the
 *   source leaves open; the default map below is the "degrees" hypothesis.
 */
static void test_needs_hardware_contract(void)
{
    struct ntasi_las_report report;
    struct ntasi_las_scale scale;
    struct ntasi_las_scale full_scale;
    int32_t centi = 0;
    int32_t full_centi = 0;
    bool clamped = true;
    /* A fakehid EPIC payload exactly as it arrives after the 0x28 header: a
     * kind byte, the angle at offset 1, then trailing bytes the decode must
     * ignore rather than treat as an inner header to skip. */
    const uint8_t payload[] = { 0xec, 130, 0xde, 0xad, 0xbe, 0xef };

    memset(&report, 0xcd, sizeof(report));
    check(ntasi_las_report_decode(payload, sizeof(payload), &report) == NTASI_LAS_OK,
          "a realistic fakehid payload decodes");
    check(report.raw_angle == 130,
          "the angle is EPIC-payload[1] with NO sub-header stripped");
    check(report.kind == 0xec, "payload[0] is the kind byte, never consumed upstream");
    check(NTASI_LAS_MIN_PAYLOAD_LEN == 2u,
          "two bytes is the minimum an angle needs: [0] kind, [1] angle");

    /* The shipped NEEDS-HARDWARE default: 100/1 + 0 == "the byte is degrees". */
    ntasi_las_scale_default(&scale);
    check(scale.numerator == 100 && scale.denominator == 1 &&
              scale.offset_centidegrees == 0,
          "the unresolved default is the 100/1+0 degrees hypothesis");
    check(ntasi_las_scale_is_identity(&scale), "and it is the identity map");

    /* Under the degrees hypothesis a plausible ~130-degree hinge stop reads
     * 13000 centidegrees, unclamped and well inside the 360-degree ceiling. */
    check(ntasi_las_raw_to_centidegrees(&scale, 130, &centi, &clamped) == NTASI_LAS_OK,
          "raw 130 converts under the default");
    check(centi == 13000 && !clamped, "raw 130 is 130.00 degrees, unclamped");

    /* The alternative the telemetry exists to test -- byte as a fraction of a
     * 180-degree full scale -- maps the SAME raw byte to a DIFFERENT angle.
     * That divergence is exactly what one lid sweep resolves; both are valid
     * affine maps the registry can select without a rebuild. */
    full_scale.numerator = 18000;
    full_scale.denominator = 255;
    full_scale.offset_centidegrees = 0;
    check(ntasi_las_scale_validate(&full_scale) == NTASI_LAS_OK,
          "the full-scale alternative validates");
    check(ntasi_las_raw_to_centidegrees(&full_scale, 130, &full_centi, &clamped) ==
              NTASI_LAS_OK,
          "raw 130 converts under the full-scale alternative");
    check(full_centi != centi,
          "the two hypotheses disagree on the same byte -- the hardware ambiguity");
}

/* -- scale --------------------------------------------------------------- */

static void test_scale_default(void)
{
    struct ntasi_las_scale scale;
    int32_t centi = 0;
    bool clamped = true;

    ntasi_las_scale_default(&scale);
    check(ntasi_las_scale_is_identity(&scale), "the default is the identity scale");
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_OK, "the default validates");

    check(ntasi_las_raw_to_centidegrees(&scale, 0, &centi, &clamped) == NTASI_LAS_OK,
          "raw 0 converts");
    check(centi == 0 && !clamped, "raw 0 is 0.00 degrees, unclamped");

    check(ntasi_las_raw_to_centidegrees(&scale, 90, &centi, &clamped) == NTASI_LAS_OK,
          "raw 90 converts");
    check(centi == 9000 && !clamped, "raw 90 is 90.00 degrees under the assumption");

    check(ntasi_las_raw_to_centidegrees(&scale, 255, &centi, &clamped) == NTASI_LAS_OK,
          "raw 255 converts");
    check(centi == 25500 && !clamped,
          "raw 255 is 255.00 degrees, still inside the 360-degree ceiling");
}

static void test_scale_override(void)
{
    struct ntasi_las_scale scale;
    struct ntasi_las_sensor sensor;
    int32_t centi = 0;
    bool clamped = false;

    /*
     * The alternative hypothesis the telemetry exists to test: the byte is a
     * fraction of a 180-degree full scale rather than whole degrees.  Then
     * numerator/denominator = 18000/255.
     */
    scale.numerator = 18000;
    scale.denominator = 255;
    scale.offset_centidegrees = 0;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_OK,
          "a full-scale mapping validates");
    check(!ntasi_las_scale_is_identity(&scale),
          "a full-scale mapping is not the identity");
    check(ntasi_las_raw_to_centidegrees(&scale, 255, &centi, &clamped) == NTASI_LAS_OK &&
              centi == 18000,
          "full scale maps 255 to 180.00 degrees");
    check(ntasi_las_raw_to_centidegrees(&scale, 0, &centi, &clamped) == NTASI_LAS_OK &&
              centi == 0,
          "full scale maps 0 to 0.00 degrees");

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_scale(&sensor, &scale) == NTASI_LAS_OK,
          "a valid scale is accepted by the sensor");
    check(sensor.scale.numerator == 18000, "the sensor stored the numerator");
}

static void test_scale_guards(void)
{
    struct ntasi_las_scale scale;
    struct ntasi_las_sensor sensor;
    int32_t centi = 0;
    bool clamped = false;

    ntasi_las_scale_default(&scale);

    scale.denominator = 0;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_ERR_ARGUMENT,
          "a zero denominator is refused");
    check(ntasi_las_raw_to_centidegrees(&scale, 10, &centi, &clamped) ==
              NTASI_LAS_ERR_ARGUMENT,
          "conversion refuses a zero denominator rather than dividing by it");

    scale.denominator = -1;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_ERR_ARGUMENT,
          "a negative denominator is refused");

    ntasi_las_scale_default(&scale);
    scale.numerator = -100;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_ERR_ARGUMENT,
          "a negative numerator is refused: the hinge does not run backwards");

    ntasi_las_scale_default(&scale);
    scale.offset_centidegrees = 40000;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_ERR_RANGE,
          "an offset outside the representable range is refused");

    /* A scale whose whole domain saturates the ceiling carries no information. */
    scale.numerator = 1000;
    scale.denominator = 1;
    scale.offset_centidegrees = 36000;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_ERR_RANGE,
          "a scale that pins the entire domain to the ceiling is refused");

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_scale(&sensor, &scale) == NTASI_LAS_ERR_RANGE,
          "the sensor refuses an invalid scale");
    check(ntasi_las_scale_is_identity(&sensor.scale),
          "a refused scale leaves the previous one in place");
    check(ntasi_las_sensor_set_scale(&sensor, NULL) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL scale is refused");
}

static void test_scale_clamping(void)
{
    struct ntasi_las_scale scale;
    int32_t centi = 0;
    bool clamped = false;

    /* Gain large enough that the top of the domain runs past 360 degrees. */
    scale.numerator = 200;
    scale.denominator = 1;
    scale.offset_centidegrees = 0;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_OK, "a 2x gain validates");

    check(ntasi_las_raw_to_centidegrees(&scale, 100, &centi, &clamped) == NTASI_LAS_OK,
          "raw 100 converts under a 2x gain");
    check(centi == 20000 && !clamped, "raw 100 is 200.00 degrees, unclamped");

    check(ntasi_las_raw_to_centidegrees(&scale, 255, &centi, &clamped) == NTASI_LAS_OK,
          "raw 255 converts under a 2x gain");
    check(centi == NTASI_LAS_MAX_CENTIDEGREES,
          "the result is clamped to the 360-degree ceiling");
    check(clamped, "the clamp is reported, because a clamp means the scale is wrong");

    /* A negative offset drives the bottom of the domain below zero. */
    scale.numerator = 100;
    scale.denominator = 1;
    scale.offset_centidegrees = -1000;
    check(ntasi_las_scale_validate(&scale) == NTASI_LAS_OK,
          "a negative offset validates when part of the domain survives");
    check(ntasi_las_raw_to_centidegrees(&scale, 0, &centi, &clamped) == NTASI_LAS_OK,
          "raw 0 converts under a negative offset");
    check(centi == 0 && clamped, "the result is clamped to zero and says so");
}

/* -- sensor state machine ------------------------------------------------ */

static void test_sensor_init(void)
{
    struct ntasi_las_sensor sensor;

    ntasi_las_sensor_init(&sensor);
    /*
     * NOT_AVAILABLE, not INITIALIZING.  Until the "las" service has actually
     * announced itself there is no evidence a lid angle sensor exists on this
     * machine, and Windows reads INITIALIZING as a promise of data.
     */
    check(sensor.state == NTASI_LAS_STATE_NOT_AVAILABLE,
          "a fresh sensor is NOT_AVAILABLE");
    check(sensor.reporting == NTASI_LAS_REPORTING_ALL_EVENTS,
          "a fresh sensor reports all events");
    check(sensor.power == NTASI_LAS_POWER_D0_FULL, "a fresh sensor is in D0");
    check(sensor.report_interval_ms == 0, "no interval by default");
    check(sensor.change_sensitivity_centi == 0, "no change threshold by default");
    check(!sensor.have_sample, "no sample yet");
    check(!sensor.observed_any, "no observation yet");
    check(sensor.samples_received == 0 && sensor.samples_published == 0,
          "the counters start at zero");
}

static void test_sensor_setters(void)
{
    struct ntasi_las_sensor sensor;

    ntasi_las_sensor_init(&sensor);

    check(ntasi_las_sensor_set_state(&sensor, NTASI_LAS_STATE_READY) == NTASI_LAS_OK,
          "READY is a legal state");
    check(sensor.state == NTASI_LAS_STATE_READY, "the state was stored");
    check(ntasi_las_sensor_set_state(&sensor, (enum ntasi_las_sensor_state)7) ==
              NTASI_LAS_ERR_ARGUMENT,
          "a state past ERROR is refused");
    check(sensor.state == NTASI_LAS_STATE_READY, "a refused state changes nothing");

    check(ntasi_las_sensor_set_reporting(&sensor, 5) == NTASI_LAS_OK,
          "selector 5 is the last legal reporting state");
    check(ntasi_las_sensor_set_reporting(&sensor, 6) == NTASI_LAS_ERR_ARGUMENT,
          "selector 6 is past the descriptor's logical maximum");

    check(ntasi_las_sensor_set_power(&sensor, 5) == NTASI_LAS_OK,
          "selector 5 is the last legal power state");
    check(ntasi_las_sensor_set_power(&sensor, 6) == NTASI_LAS_ERR_ARGUMENT,
          "selector 6 is past the descriptor's logical maximum");

    check(ntasi_las_sensor_set_report_interval(&sensor, 60000) == NTASI_LAS_OK,
          "60 seconds is the maximum interval");
    check(ntasi_las_sensor_set_report_interval(&sensor, 60001) == NTASI_LAS_ERR_RANGE,
          "a longer interval is refused");
    check(sensor.report_interval_ms == 60000, "a refused interval changes nothing");

    check(ntasi_las_sensor_set_sensitivity(&sensor, 36000) == NTASI_LAS_OK,
          "36000 centidegrees is the maximum sensitivity");
    check(ntasi_las_sensor_set_sensitivity(&sensor, 36001) == NTASI_LAS_ERR_RANGE,
          "a larger threshold is refused");
}

static void test_ingest_publishes_first_sample(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report = { 0xec, 90 };
    struct ntasi_las_sample sample;

    ntasi_las_sensor_init(&sensor);
    sensor.report_interval_ms = 1000;
    sensor.change_sensitivity_centi = 500;

    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_OK,
          "the first sample ingests");
    check(sample.publish,
          "the first sample always publishes, whatever the filter says");
    check(sample.centidegrees == 9000, "90 raw is 90.00 degrees");
    check(sample.raw == 90, "the raw byte is carried through");
    check(sample.event == NTASI_LAS_EVENT_DATA_UPDATED, "the event is DATA_UPDATED");
    check(sensor.samples_received == 1 && sensor.samples_published == 1,
          "both counters moved");
    check(sensor.observed_any && sensor.observed_raw_min == 90 &&
              sensor.observed_raw_max == 90,
          "the observed range opened at 90");
}

static void test_ingest_change_sensitivity(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report;
    struct ntasi_las_sample sample;

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_sensitivity(&sensor, 500) == NTASI_LAS_OK,
          "a five-degree threshold is set");

    report.kind = 0;
    report.raw_angle = 90;
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_OK &&
              sample.publish,
          "the first sample publishes");

    /* 92 - 90 == 2 degrees == 200 centidegrees, below the 500 threshold. */
    report.raw_angle = 92;
    check(ntasi_las_sensor_ingest(&sensor, &report, 100, &sample) == NTASI_LAS_OK,
          "a small change ingests");
    check(!sample.publish, "a change below the threshold is suppressed");
    check(sensor.samples_received == 2 && sensor.samples_published == 1,
          "a suppressed sample is still counted as received");

    /* 96 - 90 == 6 degrees == 600 centidegrees, above the threshold. */
    report.raw_angle = 96;
    check(ntasi_las_sensor_ingest(&sensor, &report, 200, &sample) == NTASI_LAS_OK &&
              sample.publish,
          "a change above the threshold publishes");
    check(sensor.last_raw == 96, "the filter's reference moved to the published value");

    /*
     * The reference is the last PUBLISHED sample, not the last received one:
     * 92 was suppressed, so the comparison at 96 was against 90, not 92.
     * Going back to 92 is now a 4-degree move from 96 and must be suppressed.
     */
    report.raw_angle = 92;
    check(ntasi_las_sensor_ingest(&sensor, &report, 300, &sample) == NTASI_LAS_OK &&
              !sample.publish,
          "the change filter measures against the last published value");

    check(sensor.observed_raw_min == 90 && sensor.observed_raw_max == 96,
          "the observed range covers suppressed samples too");
}

static void test_ingest_report_interval(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report;
    struct ntasi_las_sample sample;

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_report_interval(&sensor, 1000) == NTASI_LAS_OK,
          "a one-second interval is set");

    report.kind = 0;
    report.raw_angle = 10;
    check(ntasi_las_sensor_ingest(&sensor, &report, 5000, &sample) == NTASI_LAS_OK &&
              sample.publish,
          "the first sample publishes at t=5000");

    report.raw_angle = 20;
    check(ntasi_las_sensor_ingest(&sensor, &report, 5999, &sample) == NTASI_LAS_OK &&
              !sample.publish,
          "999 ms later is inside the interval");

    check(ntasi_las_sensor_ingest(&sensor, &report, 6000, &sample) == NTASI_LAS_OK &&
              sample.publish,
          "exactly 1000 ms later is outside the interval");

    /*
     * A clock that goes backwards means the caller restarted its time source.
     * Holding samples until it catches up would strand the sensor, so the
     * backwards case publishes.
     */
    report.raw_angle = 30;
    check(ntasi_las_sensor_ingest(&sensor, &report, 10, &sample) == NTASI_LAS_OK &&
              sample.publish,
          "a backwards clock publishes rather than stalling");
}

static void test_ingest_gates_are_conjunctive(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report;
    struct ntasi_las_sample sample;

    /*
     * The two filters are AND, not OR: clearing the change threshold does not
     * bypass the report interval.  This test exists because the header once
     * claimed the opposite, and the claim was wrong.  It is also why both
     * filters ship disarmed.
     */
    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_report_interval(&sensor, 5000) == NTASI_LAS_OK, "interval");
    check(ntasi_las_sensor_set_sensitivity(&sensor, 100) == NTASI_LAS_OK, "sensitivity");

    report.kind = 0;
    report.raw_angle = 120;
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_OK &&
              sample.publish,
          "the first sample publishes");

    report.raw_angle = 5;
    check(ntasi_las_sensor_ingest(&sensor, &report, 50, &sample) == NTASI_LAS_OK,
          "a large move 50 ms later ingests");
    check(!sample.publish,
          "a large movement inside the interval is still suppressed");
    check(sensor.report_interval_ms == 5000, "the interval is unchanged");
}

static void test_ingest_reporting_and_power_gates(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report = { 0, 45 };
    struct ntasi_las_sample sample;

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_reporting(&sensor,
                                         (uint32_t)NTASI_LAS_REPORTING_NO_EVENTS) ==
              NTASI_LAS_OK,
          "the host asked for no events");
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_OK &&
              !sample.publish,
          "NO_EVENTS suppresses even the first sample");
    check(sensor.samples_received == 1,
          "a suppressed sample is still counted, so a silent coprocessor is "
          "distinguishable from a silencing filter");
    check(!sensor.have_sample,
          "a suppressed sample does not become the change filter's reference");

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_power(&sensor, (uint32_t)NTASI_LAS_POWER_D4_OFF) ==
              NTASI_LAS_OK,
          "the host powered the sensor off");
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_OK &&
              !sample.publish,
          "D4 suppresses reporting");
    check(sensor.observed_any && sensor.observed_raw_min == 45,
          "the observed range still records what the coprocessor sent");
}

static void test_ingest_observations(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report;
    struct ntasi_las_sample sample;
    struct ntasi_las_scale scale;
    uint32_t i;
    static const uint8_t sequence[] = { 100, 3, 250, 87, 0, 255 };

    ntasi_las_sensor_init(&sensor);
    report.kind = 0xec;
    for (i = 0; i < (uint32_t)(sizeof(sequence) / sizeof(sequence[0])); i++) {
        report.raw_angle = sequence[i];
        check(ntasi_las_sensor_ingest(&sensor, &report, i, &sample) == NTASI_LAS_OK,
              "the sequence ingests");
    }
    check(sensor.observed_raw_min == 0, "the minimum observed raw byte is 0");
    check(sensor.observed_raw_max == 255, "the maximum observed raw byte is 255");
    check(sensor.samples_received == 6, "every sample was counted");
    check(sensor.samples_clamped == 0,
          "nothing clamps under the identity scale: 255 degrees < 360");

    /* Under a 2x gain the top of the sequence must clamp and be counted. */
    ntasi_las_sensor_init(&sensor);
    scale.numerator = 200;
    scale.denominator = 1;
    scale.offset_centidegrees = 0;
    check(ntasi_las_sensor_set_scale(&sensor, &scale) == NTASI_LAS_OK, "2x gain set");
    report.raw_angle = 255;
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_OK,
          "the clamping sample ingests");
    check(sample.clamped && sensor.samples_clamped == 1, "the clamp was counted");

    ntasi_las_sensor_note_malformed(&sensor);
    ntasi_las_sensor_note_malformed(&sensor);
    check(sensor.samples_malformed == 2, "malformed payloads are counted separately");
    check(sensor.samples_received == 1,
          "a malformed payload is not counted as a received sample");
}

static void test_ingest_guards(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report = { 0, 1 };
    struct ntasi_las_sample sample;

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_ingest(NULL, &report, 0, &sample) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL sensor is refused");
    check(ntasi_las_sensor_ingest(&sensor, NULL, 0, &sample) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL report is refused");
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, NULL) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL sample is refused");
    check(sensor.samples_received == 0, "a refused call counts nothing");

    /* A corrupted scale must not divide by zero inside ingest. */
    sensor.scale.denominator = 0;
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_ERR_ARGUMENT,
          "ingest refuses a corrupted scale rather than dividing by zero");
    check(sensor.samples_received == 0, "a refused conversion counts nothing");
}

/* -- the announced-service name table ------------------------------------ */

static void test_name_table(void)
{
    struct ntasi_las_name_table table;
    char name[NTASI_LAS_ANNOUNCE_NAME_MAX + 2];

    ntasi_las_name_table_init(&table);
    check(table.count == 0 && table.dropped == 0, "a fresh name table is empty");

    /* The three names aop.rs:732-736 knows. */
    check(ntasi_las_name_table_record(&table, "aop-audio", 9) == NTASI_LAS_OK,
          "the audio service name records");
    check(ntasi_las_name_table_record(&table, "las", 3) == NTASI_LAS_OK,
          "the lid angle service name records");
    check(ntasi_las_name_table_record(&table, "als", 3) == NTASI_LAS_OK,
          "the ambient light service name records");
    check(table.count == 3, "three distinct names");

    check(memcmp(table.names[0], "aop-audio", 9) == 0, "slot 0 holds the raw bytes");
    check(table.names[0][9] == 0,
          "slots are NUL-PADDED to the full wire width, not NUL-terminated");
    check(table.names[0][NTASI_LAS_ANNOUNCE_NAME_MAX - 1] == 0, "padded to the end");

    /* A re-announcement is normal and must not consume a slot. */
    check(ntasi_las_name_table_record(&table, "las", 3) == NTASI_LAS_OK,
          "a repeat announcement succeeds");
    check(table.count == 3, "but it does not consume a second slot");
    check(table.dropped == 0, "and it is not a drop");

    check(ntasi_las_name_table_contains(&table, "las", 3), "\"las\" is present");
    check(!ntasi_las_name_table_contains(&table, "nope", 4), "an unknown name is absent");
    /*
     * A prefix must not match. If the padding were not compared, "la" would
     * match the stored "las" and a distinct service would look already-seen.
     */
    check(!ntasi_las_name_table_contains(&table, "la", 2),
          "a prefix of a stored name does not match");
    check(!ntasi_las_name_table_contains(&table, "aop-audio2", 10),
          "a stored name that is a prefix of the candidate does not match");

    /* Guards. */
    check(ntasi_las_name_table_record(&table, NULL, 3) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL name is refused");
    check(ntasi_las_name_table_record(NULL, "las", 3) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL table is refused");
    check(ntasi_las_name_table_record(&table, "", 0) == NTASI_LAS_ERR_MALFORMED,
          "an empty name is refused");
    memset(name, 'x', sizeof(name));
    check(ntasi_las_name_table_record(&table, name, NTASI_LAS_ANNOUNCE_NAME_MAX) ==
              NTASI_LAS_OK,
          "a name filling the 20-byte wire field is legal");
    check(ntasi_las_name_table_record(&table, name, NTASI_LAS_ANNOUNCE_NAME_MAX + 1u) ==
              NTASI_LAS_ERR_MALFORMED,
          "a name longer than the wire field cannot have come off the wire");
    check(table.count == 4, "only the legal names were stored");
}

static void test_name_table_capacity(void)
{
    struct ntasi_las_name_table table;
    char name[8];
    uint32_t i;

    ntasi_las_name_table_init(&table);
    for (i = 0; i < NTASI_LAS_ANNOUNCE_NAME_SLOTS; i++) {
        snprintf(name, sizeof(name), "svc%u", i);
        check(ntasi_las_name_table_record(&table, name, strlen(name)) == NTASI_LAS_OK,
              "a name fits");
    }
    check(table.count == NTASI_LAS_ANNOUNCE_NAME_SLOTS, "the table is full");
    check(table.dropped == 0, "nothing was dropped yet");

    check(ntasi_las_name_table_record(&table, "overflow", 8) == NTASI_LAS_ERR_CAPACITY,
          "a new name with no free slot is refused");
    check(table.dropped == 1,
          "the shortfall is COUNTED: a table too small says so rather than "
          "silently truncating the answer it exists to give");
    check(table.count == NTASI_LAS_ANNOUNCE_NAME_SLOTS, "the count did not move");

    /* A KNOWN name still succeeds when full -- it needs no slot. */
    check(ntasi_las_name_table_record(&table, "svc0", 4) == NTASI_LAS_OK,
          "an already-recorded name succeeds even when the table is full");
    check(table.dropped == 1, "and does not count as a drop");
}

int main(void)
{
    test_service_name();
    test_report_classification();
    test_report_decode();
    test_needs_hardware_contract();
    test_scale_default();
    test_scale_override();
    test_scale_guards();
    test_scale_clamping();
    test_sensor_init();
    test_sensor_setters();
    test_ingest_publishes_first_sample();
    test_ingest_change_sensitivity();
    test_ingest_report_interval();
    test_ingest_gates_are_conjunctive();
    test_ingest_reporting_and_power_gates();
    test_ingest_observations();
    test_ingest_guards();
    test_name_table();
    test_name_table_capacity();
    printf("apple-lid-angle: AOP \"las\" decode and publishing policy passed\n");
    return 0;
}
