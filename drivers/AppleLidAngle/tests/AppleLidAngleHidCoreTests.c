/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "../AppleLidAngleHidCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-lid-angle-hid: FAIL: %s\n", what);
        exit(1);
    }
}

/* -- descriptor ---------------------------------------------------------- */

static void test_descriptor_accessors(void)
{
    uint8_t buffer[NTASI_LAS_HID_DESCRIPTOR_LEN + 8];
    size_t length = 0;
    const uint8_t *direct;
    size_t direct_length = 0;

    memset(buffer, 0xcd, sizeof(buffer));
    check(ntasi_las_hid_descriptor(buffer, sizeof(buffer), &length) == NTASI_LAS_OK,
          "the descriptor copies out");
    check(length == NTASI_LAS_HID_DESCRIPTOR_LEN,
          "the copied length is the declared length");
    check(buffer[NTASI_LAS_HID_DESCRIPTOR_LEN] == 0xcd,
          "the copy did not run past the descriptor");

    direct = ntasi_las_hid_descriptor_bytes(&direct_length);
    check(direct != NULL, "the direct pointer is non-NULL");
    check(direct_length == NTASI_LAS_HID_DESCRIPTOR_LEN, "both accessors agree");
    check(memcmp(direct, buffer, NTASI_LAS_HID_DESCRIPTOR_LEN) == 0,
          "both accessors return the same bytes");

    /*
     * Truncation is refused, not silently performed.  VHF retains the pointer
     * and length it is handed; a short descriptor produces a collection that
     * cannot be bound, with no error reported anywhere.
     */
    check(ntasi_las_hid_descriptor(buffer, NTASI_LAS_HID_DESCRIPTOR_LEN - 1, &length) ==
              NTASI_LAS_ERR_CAPACITY,
          "a buffer one byte short is refused");
    check(ntasi_las_hid_descriptor(NULL, sizeof(buffer), &length) ==
              NTASI_LAS_ERR_ARGUMENT,
          "a NULL buffer is refused");
    check(ntasi_las_hid_descriptor(buffer, sizeof(buffer), NULL) ==
              NTASI_LAS_ERR_ARGUMENT,
          "a NULL length is refused");
}

static void test_descriptor_head_and_tail(void)
{
    size_t length = 0;
    const uint8_t *d = ntasi_las_hid_descriptor_bytes(&length);

    /*
     * These five bytes are the entire reason Windows binds this device.
     *   05 20        USAGE_PAGE (Sensor)               hidusage.h:59   0x0020
     *   0A E4 00     USAGE (Other: Hinge Angle)        hidusage.h:2176 0x00E4
     *   A1 01        COLLECTION (Application)
     * The pinned SDK also carries GUID_SensorType_HingeAngle
     * (sensorsdef.h:110) and PKEY_SensorData_HingeAngle (sensorsdef.h:437),
     * so the sensor stack already knows what to do with this collection.
     */
    check(d[0] == 0x05 && d[1] == 0x20, "the collection is on the Sensor usage page");
    check(d[2] == 0x0A && d[3] == 0xE4 && d[4] == 0x00,
          "the sensor type is Other: Hinge Angle (0x00E4)");
    check(d[5] == 0xA1 && d[6] == 0x01, "it is an Application collection");
    check(d[length - 1] == 0xC0, "the descriptor ends with END_COLLECTION");
}

/* Count the balanced COLLECTION / END_COLLECTION items by walking the items. */
static void test_descriptor_is_well_formed(void)
{
    size_t length = 0;
    const uint8_t *d = ntasi_las_hid_descriptor_bytes(&length);
    size_t i = 0;
    int depth = 0;
    int max_depth = 0;
    unsigned report_ids = 0;
    unsigned input_items = 0;
    unsigned feature_items = 0;

    /*
     * A real short-item walk, not a byte scan: a scan would mistake the 0xA1
     * inside a data payload for a COLLECTION.  bSize is the low two bits, with
     * the value 3 meaning four bytes.
     */
    while (i < length) {
        uint8_t prefix = d[i];
        uint8_t size_code = (uint8_t)(prefix & 0x03u);
        size_t item_size = (size_code == 3u) ? 4u : (size_t)size_code;
        uint8_t tag_type = (uint8_t)(prefix & 0xFCu);

        check(prefix != 0xFE, "the descriptor uses no long items");
        check(i + 1u + item_size <= length,
              "every item's data lies inside the descriptor");

        switch (tag_type) {
        case 0xA0: /* COLLECTION */
            depth++;
            if (depth > max_depth)
                max_depth = depth;
            break;
        case 0xC0: /* END_COLLECTION */
            depth--;
            check(depth >= 0, "no END_COLLECTION without a matching COLLECTION");
            break;
        case 0x84: /* REPORT_ID */
            report_ids++;
            break;
        case 0x80: /* INPUT */
            input_items++;
            check(depth > 0, "INPUT items are inside a collection");
            break;
        case 0xB0: /* FEATURE */
            feature_items++;
            check(depth > 0, "FEATURE items are inside a collection");
            break;
        default:
            break;
        }
        i += 1u + item_size;
    }

    check(i == length, "the item walk consumed the descriptor exactly");
    check(depth == 0, "every COLLECTION is closed");
    check(max_depth == 2, "logical collections nest exactly one deep");
    check(report_ids == 2, "there are exactly two reports: one feature, one input");
    check(input_items == 3, "the input report has state, event and angle");
    check(feature_items == 8,
          "the feature report has eight items: connection, reporting, power, "
          "status, interval, sensitivity, maximum and minimum");
}

/*
 * The enums in AppleLidAngleCore.h are the zero-based selector indices an HID
 * array field reports.  If an enum grows past the LOGICAL_MAXIMUM the
 * descriptor declares, the device reports a value outside its own declared
 * range and the sensor stack drops the report with no diagnostic.
 */
static void test_enum_ranges_match_the_descriptor(void)
{
    check((int)NTASI_LAS_STATE_ERROR == 6,
          "sensor state's last selector is 6, matching LOGICAL_MAXIMUM(6)");
    check((int)NTASI_LAS_EVENT_CHANGE_SENSITIVITY == 5,
          "sensor event's last selector is 5, matching LOGICAL_MAXIMUM(5)");
    check((int)NTASI_LAS_REPORTING_WAKE_THRESHOLD_EVENTS == 5,
          "reporting state's last selector is 5, matching LOGICAL_MAXIMUM(5)");
    check((int)NTASI_LAS_POWER_D4_OFF == 5,
          "power state's last selector is 5, matching LOGICAL_MAXIMUM(5)");
    check((int)NTASI_LAS_CONNECTION_PC_EXTERNAL == 2,
          "connection type's last selector is 2, matching LOGICAL_MAXIMUM(2)");
}

/* -- input report -------------------------------------------------------- */

static void test_pack_input(void)
{
    struct ntasi_las_hid_input input;
    uint8_t buffer[NTASI_LAS_HID_INPUT_REPORT_LEN + 4];
    size_t length = 0;

    memset(buffer, 0xcd, sizeof(buffer));
    input.state = NTASI_LAS_STATE_READY;
    input.event = NTASI_LAS_EVENT_DATA_UPDATED;
    input.centidegrees = 9000; /* 90.00 degrees */

    check(ntasi_las_hid_pack_input(&input, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_OK,
          "a normal input report packs");
    check(length == NTASI_LAS_HID_INPUT_REPORT_LEN, "the input report is five bytes");
    check(buffer[0] == NTASI_LAS_HID_REPORT_ID_INPUT, "byte 0 is the input report id");
    check(buffer[1] == (uint8_t)NTASI_LAS_STATE_READY, "byte 1 is the sensor state");
    check(buffer[2] == (uint8_t)NTASI_LAS_EVENT_DATA_UPDATED, "byte 2 is the event");
    check(buffer[3] == 0x28 && buffer[4] == 0x23,
          "bytes 3..4 are 9000 little-endian");
    check(buffer[NTASI_LAS_HID_INPUT_REPORT_LEN] == 0xcd,
          "packing did not run past the report");

    /* The ceiling is representable; one past it is not. */
    input.centidegrees = NTASI_LAS_MAX_CENTIDEGREES;
    check(ntasi_las_hid_pack_input(&input, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_OK,
          "360.00 degrees packs");
    input.centidegrees = NTASI_LAS_MAX_CENTIDEGREES + 1;
    check(ntasi_las_hid_pack_input(&input, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_ERR_RANGE,
          "an angle past the declared logical maximum is refused, not wrapped");
    input.centidegrees = -1;
    check(ntasi_las_hid_pack_input(&input, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_ERR_RANGE,
          "a negative angle is refused, not wrapped into the u16");

    input.centidegrees = 0;
    input.state = (enum ntasi_las_sensor_state)7;
    check(ntasi_las_hid_pack_input(&input, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_ERR_ARGUMENT,
          "a state past the descriptor's logical maximum is refused");
    input.state = NTASI_LAS_STATE_READY;
    input.event = (enum ntasi_las_sensor_event)6;
    check(ntasi_las_hid_pack_input(&input, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_ERR_ARGUMENT,
          "an event past the descriptor's logical maximum is refused");

    input.event = NTASI_LAS_EVENT_DATA_UPDATED;
    check(ntasi_las_hid_pack_input(&input, buffer,
                                   NTASI_LAS_HID_INPUT_REPORT_LEN - 1, &length) ==
              NTASI_LAS_ERR_CAPACITY,
          "a short buffer is refused");
    check(ntasi_las_hid_pack_input(NULL, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_ERR_ARGUMENT,
          "a NULL input is refused");
}

static void test_input_from_sample(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_report report = { 0xec, 105 };
    struct ntasi_las_sample sample;
    struct ntasi_las_hid_input input;
    uint8_t buffer[NTASI_LAS_HID_INPUT_REPORT_LEN];
    size_t length = 0;

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_state(&sensor, NTASI_LAS_STATE_READY) == NTASI_LAS_OK,
          "the sensor is READY once the las service bound");
    check(ntasi_las_sensor_ingest(&sensor, &report, 0, &sample) == NTASI_LAS_OK &&
              sample.publish,
          "a sample publishes");

    check(ntasi_las_hid_input_from_sample(&sensor, &sample, &input) == NTASI_LAS_OK,
          "the sample becomes an input report body");
    check(input.state == NTASI_LAS_STATE_READY,
          "the report carries the sensor's state, not the sample's");
    check(input.centidegrees == 10500, "105 raw is 105.00 degrees");
    check(ntasi_las_hid_pack_input(&input, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_OK,
          "the derived report packs");
    check(buffer[3] == 0x04 && buffer[4] == 0x29, "10500 little-endian is 04 29");
}

/* -- feature report ------------------------------------------------------ */

static void test_feature_round_trip(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_hid_feature feature;
    struct ntasi_las_hid_feature parsed;
    uint8_t buffer[NTASI_LAS_HID_FEATURE_REPORT_LEN + 4];
    size_t length = 0;

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_sensor_set_state(&sensor, NTASI_LAS_STATE_READY) == NTASI_LAS_OK,
          "READY");
    check(ntasi_las_sensor_set_report_interval(&sensor, 250) == NTASI_LAS_OK, "interval");
    check(ntasi_las_sensor_set_sensitivity(&sensor, 150) == NTASI_LAS_OK, "sensitivity");

    check(ntasi_las_hid_feature_from_sensor(&sensor, &feature) == NTASI_LAS_OK,
          "the sensor's policy becomes a feature body");
    check(feature.connection == NTASI_LAS_CONNECTION_PC_INTEGRATED,
          "the lid is part of the chassis, so the sensor is PC_INTEGRATED");
    check(feature.status == NTASI_LAS_STATE_READY, "the status mirrors the state");
    check(feature.report_interval_ms == 250, "the interval is carried");
    check(feature.change_sensitivity_centi == 150, "the sensitivity is carried");
    check(feature.maximum_centidegrees == NTASI_LAS_MAX_CENTIDEGREES,
          "the maximum is the descriptor's logical maximum");
    check(feature.minimum_centidegrees == 0, "the minimum is zero");

    memset(buffer, 0xcd, sizeof(buffer));
    check(ntasi_las_hid_pack_feature(&feature, buffer, sizeof(buffer), &length) ==
              NTASI_LAS_OK,
          "the feature report packs");
    check(length == NTASI_LAS_HID_FEATURE_REPORT_LEN,
          "the feature report is fifteen bytes");
    check(buffer[0] == NTASI_LAS_HID_REPORT_ID_FEATURE, "byte 0 is the feature id");
    check(buffer[NTASI_LAS_HID_FEATURE_REPORT_LEN] == 0xcd,
          "packing did not run past the report");
    check(buffer[5] == 250 && buffer[6] == 0 && buffer[7] == 0 && buffer[8] == 0,
          "the interval is a little-endian u32");

    memset(&parsed, 0xcd, sizeof(parsed));
    check(ntasi_las_hid_parse_feature(buffer, length, &parsed) == NTASI_LAS_OK,
          "the packed report parses back");
    check(parsed.connection == feature.connection && parsed.reporting == feature.reporting &&
              parsed.power == feature.power && parsed.status == feature.status &&
              parsed.report_interval_ms == feature.report_interval_ms &&
              parsed.change_sensitivity_centi == feature.change_sensitivity_centi &&
              parsed.maximum_centidegrees == feature.maximum_centidegrees &&
              parsed.minimum_centidegrees == feature.minimum_centidegrees,
          "every field survives the round trip");
}

static void test_feature_parse_guards(void)
{
    struct ntasi_las_hid_feature parsed;
    struct ntasi_las_hid_feature before;
    uint8_t buffer[NTASI_LAS_HID_FEATURE_REPORT_LEN];

    memset(buffer, 0, sizeof(buffer));
    buffer[0] = NTASI_LAS_HID_REPORT_ID_FEATURE;
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) == NTASI_LAS_OK,
          "an all-zero body parses");

    buffer[0] = NTASI_LAS_HID_REPORT_ID_INPUT;
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_MISMATCH,
          "a body carrying the input report id is refused");

    buffer[0] = NTASI_LAS_HID_REPORT_ID_FEATURE;
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer) - 1, &parsed) ==
              NTASI_LAS_ERR_MALFORMED,
          "a short body is refused");

    buffer[1] = 3; /* connection type past PC_EXTERNAL */
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_MALFORMED,
          "an out-of-range connection selector is refused");
    buffer[1] = 0;

    buffer[2] = 6; /* reporting state past WAKE_THRESHOLD */
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_MALFORMED,
          "an out-of-range reporting selector is refused");
    buffer[2] = 0;

    buffer[3] = 6; /* power state past D4 */
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_MALFORMED,
          "an out-of-range power selector is refused");
    buffer[3] = 0;

    buffer[4] = 7; /* sensor status past ERROR */
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_MALFORMED,
          "an out-of-range status selector is refused");
    buffer[4] = 0;

    /* Interval 0xFFFFFFFF: legal in the descriptor's range, past our bound. */
    buffer[5] = 0xff;
    buffer[6] = 0xff;
    buffer[7] = 0xff;
    buffer[8] = 0x7f;
    memset(&parsed, 0x5a, sizeof(parsed));
    before = parsed;
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_RANGE,
          "an interval past the driver's 60-second bound is refused");
    check(memcmp(&parsed, &before, sizeof(parsed)) == 0,
          "a rejected interval leaves the caller's feature unchanged");
    buffer[5] = buffer[6] = buffer[7] = buffer[8] = 0;

    buffer[9] = 0xff;
    buffer[10] = 0xff; /* sensitivity 65535 > 36000 */
    before = parsed;
    check(ntasi_las_hid_parse_feature(buffer, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_RANGE,
          "a sensitivity past the descriptor's logical maximum is refused");
    check(memcmp(&parsed, &before, sizeof(parsed)) == 0,
          "a rejected sensitivity leaves the caller's feature unchanged");

    check(ntasi_las_hid_parse_feature(NULL, sizeof(buffer), &parsed) ==
              NTASI_LAS_ERR_ARGUMENT,
          "a NULL body is refused");
}

static void test_feature_apply_is_all_or_nothing(void)
{
    struct ntasi_las_sensor sensor;
    struct ntasi_las_hid_feature feature;

    ntasi_las_sensor_init(&sensor);
    check(ntasi_las_hid_feature_from_sensor(&sensor, &feature) == NTASI_LAS_OK,
          "a baseline feature body");

    feature.reporting = NTASI_LAS_REPORTING_THRESHOLD_EVENTS;
    feature.power = NTASI_LAS_POWER_D1_LOW;
    feature.report_interval_ms = 500;
    feature.change_sensitivity_centi = 200;
    check(ntasi_las_hid_apply_feature(&sensor, &feature) == NTASI_LAS_OK,
          "a valid feature body applies");
    check(sensor.reporting == NTASI_LAS_REPORTING_THRESHOLD_EVENTS, "reporting applied");
    check(sensor.power == NTASI_LAS_POWER_D1_LOW, "power applied");
    check(sensor.report_interval_ms == 500, "interval applied");
    check(sensor.change_sensitivity_centi == 200, "sensitivity applied");

    /*
     * One valid field and one invalid field in the same report.  Nothing may
     * be written: a half-applied configuration is worse than a rejected one
     * because the host has no way to discover which half took.
     */
    feature.reporting = NTASI_LAS_REPORTING_ALL_EVENTS;
    feature.report_interval_ms = NTASI_LAS_REPORT_INTERVAL_MAX_MS + 1;
    check(ntasi_las_hid_apply_feature(&sensor, &feature) == NTASI_LAS_ERR_RANGE,
          "a body with one bad field is refused");
    check(sensor.reporting == NTASI_LAS_REPORTING_THRESHOLD_EVENTS,
          "the valid field in the refused body was NOT applied");
    check(sensor.report_interval_ms == 500, "the interval is unchanged");

    /*
     * `status` is not settable.  A host cannot declare the coprocessor READY;
     * the sensor's state is owned by the transport.
     */
    feature.report_interval_ms = 500;
    feature.status = NTASI_LAS_STATE_READY;
    check(ntasi_las_hid_apply_feature(&sensor, &feature) == NTASI_LAS_OK,
          "a body carrying a status applies its other fields");
    check(sensor.state == NTASI_LAS_STATE_NOT_AVAILABLE,
          "the host cannot set the sensor state through a feature report");

    check(ntasi_las_hid_apply_feature(NULL, &feature) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL sensor is refused");
    check(ntasi_las_hid_apply_feature(&sensor, NULL) == NTASI_LAS_ERR_ARGUMENT,
          "a NULL feature is refused");
}

int main(void)
{
    test_descriptor_accessors();
    test_descriptor_head_and_tail();
    test_descriptor_is_well_formed();
    test_enum_ranges_match_the_descriptor();
    test_pack_input();
    test_input_from_sample();
    test_feature_round_trip();
    test_feature_parse_guards();
    test_feature_apply_is_all_or_nothing();
    printf("apple-lid-angle-hid: hinge-angle sensor collection and reports passed\n");
    return 0;
}
