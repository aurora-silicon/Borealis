/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef NTASI_APPLE_LID_ANGLE_HID_CORE_H
#define NTASI_APPLE_LID_ANGLE_HID_CORE_H

/*
 * The Windows-visible half of the lid angle sensor: a synthetic HID sensor
 * top-level collection and its two reports.
 *
 * ==========================================================================
 * WHY HID, AND WHY THIS PARTICULAR COLLECTION
 * ==========================================================================
 * The AOP does not hand out an HID report descriptor.  Its EPIC "fakehid"
 * report is two useful bytes with no self-description (see
 * AppleLidAngleCore.h), so unlike AppleMtpHid's keyboard endpoint there is no
 * device-provided descriptor to forward -- the descriptor has to be authored.
 *
 * Given that it has to be authored, the choice is between a bespoke KMDF
 * driver with a private IOCTL and a synthetic HID sensor collection.  The HID
 * sensor collection wins outright, and the deciding evidence is in the pinned
 * SDK rather than in anybody's opinion:
 *
 *   Include/10.0.26100.0/shared/hidusage.h:2176
 *     HID_USAGE_SENSORS_OTHER_HINGE_ANGLE            ((USAGE) 0x00E4)
 *   Include/10.0.26100.0/shared/hidusage.h:2501
 *     HID_USAGE_SENSORS_DATA_FIELD_HINGE_ANGLE       ((USAGE) 0x05E1)
 *   Include/10.0.26100.0/shared/sensorsdef.h:110
 *     GUID_SensorType_HingeAngle
 *   Include/10.0.26100.0/shared/sensorsdef.h:437-438
 *     PKEY_SensorData_HingeAngle
 *
 * Windows already knows what a hinge angle sensor is, already has a sensor
 * type GUID and data-field property key for it, and already binds HID
 * collections on usage page 0x20 through its in-box HID sensor class
 * extension.  A bespoke driver would reach exactly one consumer -- itself.
 * This collection reaches Windows.Devices.Sensors.HingeAngleSensor and every
 * caller of the Sensor API without another line of code.
 *
 * The device is published through VHF, which is this repository's only HID
 * exposure mechanism (drivers/AppleMtpHid); there is no HIDCLASS miniport
 * anywhere in the tree and this driver does not introduce one.
 *
 * ==========================================================================
 * REPORT LAYOUT
 * ==========================================================================
 * Feature report, ID 1 (15 bytes including the ID):
 *   0  report id = 1
 *   1  connection type selector      (Property 0x0309)
 *   2  reporting state selector      (Property 0x0316)
 *   3  power state selector          (Property 0x0319)
 *   4  sensor status selector        (Property 0x0303)
 *   5  report interval, u32 LE, ms   (Property 0x030E)
 *   9  change sensitivity, u16 LE    (0x05E1 | modifier 0x1000)
 *  11  maximum, u16 LE               (0x05E1 | modifier 0x2000)
 *  13  minimum, u16 LE               (0x05E1 | modifier 0x3000)
 *
 * Input report, ID 2 (5 bytes including the ID):
 *   0  report id = 2
 *   1  sensor state selector         (Event 0x0201)
 *   2  sensor event selector         (Event 0x0202)
 *   3  hinge angle, u16 LE           (Data field 0x05E1)
 *
 * Every angle-shaped field carries UNIT_EXPONENT(-2), so the wire unit is
 * centidegrees and 9000 means 90.00 degrees.  The AOP's source resolution is
 * one whole degree; the extra two digits exist so that a non-identity scale
 * (AppleLidAngleCore.h) is not forced to round.
 *
 * No MMIO, no WDK dependency, no allocation.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AppleLidAngleCore.h"

/* -- report descriptor --------------------------------------------------- */

#define NTASI_LAS_HID_REPORT_ID_FEATURE 1u
#define NTASI_LAS_HID_REPORT_ID_INPUT   2u

#define NTASI_LAS_HID_FEATURE_REPORT_LEN 15u
#define NTASI_LAS_HID_INPUT_REPORT_LEN   5u

/*
 * The descriptor is a fixed literal.  Its length is asserted in the .c so a
 * mis-edited item table is a build failure rather than a device that
 * enumerates with a silently truncated collection.
 */
#define NTASI_LAS_HID_DESCRIPTOR_LEN 303u

/*
 * Copy the descriptor out.  Fails with NTASI_LAS_ERR_CAPACITY rather than
 * truncating: VHF retains the pointer it is given and a short descriptor
 * produces an unbindable collection with no error anywhere.
 */
int ntasi_las_hid_descriptor(uint8_t *out, size_t capacity, size_t *out_length);

/* Direct access for the driver, which hands VHF a pointer it must keep. */
const uint8_t *ntasi_las_hid_descriptor_bytes(size_t *out_length);

/* -- input report -------------------------------------------------------- */

struct ntasi_las_hid_input {
    enum ntasi_las_sensor_state state;
    enum ntasi_las_sensor_event event;
    int32_t                     centidegrees;
};

/*
 * Pack an input report.  Rejects a negative or out-of-range angle rather than
 * wrapping it into the u16: a value outside the declared logical range is a
 * descriptor/driver disagreement and must not be shipped to the sensor stack.
 */
int ntasi_las_hid_pack_input(const struct ntasi_las_hid_input *input, uint8_t *out,
                             size_t capacity, size_t *out_length);

/* Build the input report a sample implies, straight from the core's decision. */
int ntasi_las_hid_input_from_sample(const struct ntasi_las_sensor *sensor,
                                    const struct ntasi_las_sample *sample,
                                    struct ntasi_las_hid_input *out);

/* -- feature report ------------------------------------------------------ */

/* HID_USAGE_SENSORS_CONNECTION_TYPE_* (hidusage.h:2532-2534), 0-based. */
enum ntasi_las_connection_type {
    NTASI_LAS_CONNECTION_PC_INTEGRATED = 0,
    NTASI_LAS_CONNECTION_PC_ATTACHED = 1,
    NTASI_LAS_CONNECTION_PC_EXTERNAL = 2,
};

struct ntasi_las_hid_feature {
    enum ntasi_las_connection_type connection;
    enum ntasi_las_reporting_state reporting;
    enum ntasi_las_power_state     power;
    enum ntasi_las_sensor_state    status;
    uint32_t                       report_interval_ms;
    uint16_t                       change_sensitivity_centi;
    uint16_t                       maximum_centidegrees;
    uint16_t                       minimum_centidegrees;
};

/* Snapshot the sensor's current policy as a feature report body. */
int ntasi_las_hid_feature_from_sensor(const struct ntasi_las_sensor *sensor,
                                      struct ntasi_las_hid_feature *out);

int ntasi_las_hid_pack_feature(const struct ntasi_las_hid_feature *feature,
                               uint8_t *out, size_t capacity, size_t *out_length);

/*
 * Parse a SET_FEATURE body.  Validates every selector against its declared
 * logical maximum and both scalars against the core's bounds; a report that
 * fails validation changes nothing.  `maximum`/`minimum` are read but are not
 * settable -- they describe the sensor -- so they are returned for logging and
 * then ignored by the applier.
 */
int ntasi_las_hid_parse_feature(const uint8_t *in, size_t length,
                                struct ntasi_las_hid_feature *out);

/*
 * Apply a parsed feature report to the sensor.  All-or-nothing: every field is
 * validated before any is written, so a host that sets one bad selector cannot
 * leave the sensor half-configured.
 */
int ntasi_las_hid_apply_feature(struct ntasi_las_sensor *sensor,
                                const struct ntasi_las_hid_feature *feature);

#endif /* NTASI_APPLE_LID_ANGLE_HID_CORE_H */
