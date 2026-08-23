/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleLidAngleHidCore.h"

/*
 * The report descriptor.  Every usage value below is quoted from the pinned
 * SDK's Include/10.0.26100.0/shared/hidusage.h with its line number, so an
 * item can be checked against the header without a usage-tables PDF.
 *
 * Selector (HID Array) fields report a ZERO-BASED index into the usage list
 * that precedes them, which is why each one carries LOGICAL_MINIMUM(0) and
 * LOGICAL_MAXIMUM(count - 1).  The enums in AppleLidAngleCore.h are those
 * indices, and the host tests assert that each enum's last value equals the
 * logical maximum the descriptor declares.
 */
static const uint8_t ntasi_las_hid_report_descriptor[] = {
    0x05, 0x20,       /* USAGE_PAGE (Sensor)                    hidusage.h:59  */
    0x0A, 0xE4, 0x00, /* USAGE (Other: Hinge Angle)   0x00E4  hidusage.h:2176  */
    0xA1, 0x01,       /* COLLECTION (Application)                              */

    /* ================= feature report 1 ================= */
    0x85, NTASI_LAS_HID_REPORT_ID_FEATURE, /* REPORT_ID (1)                    */

    /* -- connection type ------------------------------------------------- */
    0x0A, 0x09, 0x03, /* USAGE (Property: Connection Type) 0x0309       :2205  */
    0xA1, 0x02,       /* COLLECTION (Logical)                                  */
    0x0A, 0x30, 0x08, /*   USAGE (PC Integrated)          0x0830        :2532  */
    0x0A, 0x31, 0x08, /*   USAGE (PC Attached)            0x0831        :2533  */
    0x0A, 0x32, 0x08, /*   USAGE (PC External)            0x0832        :2534  */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                                 */
    0x25, 0x02,       /*   LOGICAL_MAXIMUM (2)                                 */
    0x75, 0x08,       /*   REPORT_SIZE (8)                                     */
    0x95, 0x01,       /*   REPORT_COUNT (1)                                    */
    0xB1, 0x00,       /*   FEATURE (Data,Arr,Abs)                              */
    0xC0,             /* END_COLLECTION                                        */

    /* -- reporting state -------------------------------------------------- */
    0x0A, 0x16, 0x03, /* USAGE (Property: Reporting State) 0x0316       :2218  */
    0xA1, 0x02,       /* COLLECTION (Logical)                                  */
    0x0A, 0x40, 0x08, /*   USAGE (Report No Events)       0x0840        :2535  */
    0x0A, 0x41, 0x08, /*   USAGE (Report All Events)      0x0841        :2536  */
    0x0A, 0x42, 0x08, /*   USAGE (Report Threshold)       0x0842        :2537  */
    0x0A, 0x43, 0x08, /*   USAGE (Wake On No Events)      0x0843        :2538  */
    0x0A, 0x44, 0x08, /*   USAGE (Wake On All Events)     0x0844        :2539  */
    0x0A, 0x45, 0x08, /*   USAGE (Wake On Threshold)      0x0845        :2540  */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                                 */
    0x25, 0x05,       /*   LOGICAL_MAXIMUM (5)                                 */
    0x75, 0x08,       /*   REPORT_SIZE (8)                                     */
    0x95, 0x01,       /*   REPORT_COUNT (1)                                    */
    0xB1, 0x00,       /*   FEATURE (Data,Arr,Abs)                              */
    0xC0,             /* END_COLLECTION                                        */

    /* -- power state ------------------------------------------------------ */
    0x0A, 0x19, 0x03, /* USAGE (Property: Power State)    0x0319        :2221  */
    0xA1, 0x02,       /* COLLECTION (Logical)                                  */
    0x0A, 0x50, 0x08, /*   USAGE (Undefined)              0x0850        :2542  */
    0x0A, 0x51, 0x08, /*   USAGE (D0 Full Power)          0x0851        :2543  */
    0x0A, 0x52, 0x08, /*   USAGE (D1 Low Power)           0x0852        :2544  */
    0x0A, 0x53, 0x08, /*   USAGE (D2 Standby + wake)      0x0853        :2545  */
    0x0A, 0x54, 0x08, /*   USAGE (D3 Sleep + wake)        0x0854        :2546  */
    0x0A, 0x55, 0x08, /*   USAGE (D4 Power Off)           0x0855        :2547  */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                                 */
    0x25, 0x05,       /*   LOGICAL_MAXIMUM (5)                                 */
    0x75, 0x08,       /*   REPORT_SIZE (8)                                     */
    0x95, 0x01,       /*   REPORT_COUNT (1)                                    */
    0xB1, 0x00,       /*   FEATURE (Data,Arr,Abs)                              */
    0xC0,             /* END_COLLECTION                                        */

    /* -- sensor status ---------------------------------------------------- */
    0x0A, 0x03, 0x03, /* USAGE (Property: Sensor Status)  0x0303        :2199  */
    0xA1, 0x02,       /* COLLECTION (Logical)                                  */
    0x0A, 0x00, 0x08, /*   USAGE (Undefined)              0x0800        :2508  */
    0x0A, 0x01, 0x08, /*   USAGE (Ready)                  0x0801        :2509  */
    0x0A, 0x02, 0x08, /*   USAGE (Not Available)          0x0802        :2510  */
    0x0A, 0x03, 0x08, /*   USAGE (No Data)                0x0803        :2511  */
    0x0A, 0x04, 0x08, /*   USAGE (Initializing)           0x0804        :2512  */
    0x0A, 0x05, 0x08, /*   USAGE (Access Denied)          0x0805        :2513  */
    0x0A, 0x06, 0x08, /*   USAGE (Error)                  0x0806        :2514  */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                                 */
    0x25, 0x06,       /*   LOGICAL_MAXIMUM (6)                                 */
    0x75, 0x08,       /*   REPORT_SIZE (8)                                     */
    0x95, 0x01,       /*   REPORT_COUNT (1)                                    */
    0xB1, 0x00,       /*   FEATURE (Data,Arr,Abs)                              */
    0xC0,             /* END_COLLECTION                                        */

    /* -- report interval, milliseconds ------------------------------------ */
    0x0A, 0x0E, 0x03,             /* USAGE (Property: Report Interval) :2210   */
    0x15, 0x00,                   /* LOGICAL_MINIMUM (0)                       */
    0x27, 0xFF, 0xFF, 0xFF, 0x7F, /* LOGICAL_MAXIMUM (0x7FFFFFFF)              */
    0x75, 0x20,                   /* REPORT_SIZE (32)                          */
    0x95, 0x01,                   /* REPORT_COUNT (1)                          */
    0x55, 0x00,                   /* UNIT_EXPONENT (0)                         */
    0xB1, 0x02,                   /* FEATURE (Data,Var,Abs)                    */

    /* -- change sensitivity: 0x05E1 | MODIFIER_CHANGE_SENSITIVITY (0x1000) - */
    0x0A, 0xE1, 0x15,             /* USAGE (Hinge Angle | 0x1000)      :2725   */
    0x15, 0x00,                   /* LOGICAL_MINIMUM (0)                       */
    0x27, 0xA0, 0x8C, 0x00, 0x00, /* LOGICAL_MAXIMUM (36000)                   */
    0x75, 0x10,                   /* REPORT_SIZE (16)                          */
    0x95, 0x01,                   /* REPORT_COUNT (1)                          */
    0x55, 0x0E,                   /* UNIT_EXPONENT (-2)                        */
    0xB1, 0x02,                   /* FEATURE (Data,Var,Abs)                    */

    /* -- maximum: 0x05E1 | MODIFIER_MAXIMUM (0x2000) ---------------------- */
    0x0A, 0xE1, 0x25,             /* USAGE (Hinge Angle | 0x2000)      :2726   */
    0x15, 0x00,                   /* LOGICAL_MINIMUM (0)                       */
    0x27, 0xA0, 0x8C, 0x00, 0x00, /* LOGICAL_MAXIMUM (36000)                   */
    0x75, 0x10,                   /* REPORT_SIZE (16)                          */
    0x95, 0x01,                   /* REPORT_COUNT (1)                          */
    0x55, 0x0E,                   /* UNIT_EXPONENT (-2)                        */
    0xB1, 0x02,                   /* FEATURE (Data,Var,Abs)                    */

    /* -- minimum: 0x05E1 | MODIFIER_MINIMUM (0x3000) ---------------------- */
    0x0A, 0xE1, 0x35,             /* USAGE (Hinge Angle | 0x3000)      :2727   */
    0x15, 0x00,                   /* LOGICAL_MINIMUM (0)                       */
    0x27, 0xA0, 0x8C, 0x00, 0x00, /* LOGICAL_MAXIMUM (36000)                   */
    0x75, 0x10,                   /* REPORT_SIZE (16)                          */
    0x95, 0x01,                   /* REPORT_COUNT (1)                          */
    0x55, 0x0E,                   /* UNIT_EXPONENT (-2)                        */
    0xB1, 0x02,                   /* FEATURE (Data,Var,Abs)                    */

    /* ================== input report 2 ================== */
    0x85, NTASI_LAS_HID_REPORT_ID_INPUT, /* REPORT_ID (2)                      */

    /* -- sensor state ----------------------------------------------------- */
    0x0A, 0x01, 0x02, /* USAGE (Event: Sensor State)      0x0201        :2194  */
    0xA1, 0x02,       /* COLLECTION (Logical)                                  */
    0x0A, 0x00, 0x08, /*   USAGE (Undefined)              0x0800        :2508  */
    0x0A, 0x01, 0x08, /*   USAGE (Ready)                  0x0801        :2509  */
    0x0A, 0x02, 0x08, /*   USAGE (Not Available)          0x0802        :2510  */
    0x0A, 0x03, 0x08, /*   USAGE (No Data)                0x0803        :2511  */
    0x0A, 0x04, 0x08, /*   USAGE (Initializing)           0x0804        :2512  */
    0x0A, 0x05, 0x08, /*   USAGE (Access Denied)          0x0805        :2513  */
    0x0A, 0x06, 0x08, /*   USAGE (Error)                  0x0806        :2514  */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                                 */
    0x25, 0x06,       /*   LOGICAL_MAXIMUM (6)                                 */
    0x75, 0x08,       /*   REPORT_SIZE (8)                                     */
    0x95, 0x01,       /*   REPORT_COUNT (1)                                    */
    0x81, 0x00,       /*   INPUT (Data,Arr,Abs)                                */
    0xC0,             /* END_COLLECTION                                        */

    /* -- sensor event ----------------------------------------------------- */
    0x0A, 0x02, 0x02, /* USAGE (Event: Sensor Event)      0x0202        :2195  */
    0xA1, 0x02,       /* COLLECTION (Logical)                                  */
    0x0A, 0x10, 0x08, /*   USAGE (Unknown)                0x0810        :2515  */
    0x0A, 0x11, 0x08, /*   USAGE (State Changed)          0x0811        :2516  */
    0x0A, 0x12, 0x08, /*   USAGE (Property Changed)       0x0812        :2517  */
    0x0A, 0x13, 0x08, /*   USAGE (Data Updated)           0x0813        :2518  */
    0x0A, 0x14, 0x08, /*   USAGE (Poll Response)          0x0814        :2519  */
    0x0A, 0x15, 0x08, /*   USAGE (Change Sensitivity)     0x0815        :2520  */
    0x15, 0x00,       /*   LOGICAL_MINIMUM (0)                                 */
    0x25, 0x05,       /*   LOGICAL_MAXIMUM (5)                                 */
    0x75, 0x08,       /*   REPORT_SIZE (8)                                     */
    0x95, 0x01,       /*   REPORT_COUNT (1)                                    */
    0x81, 0x00,       /*   INPUT (Data,Arr,Abs)                                */
    0xC0,             /* END_COLLECTION                                        */

    /* -- the measurement -------------------------------------------------- */
    0x0A, 0xE1, 0x05,             /* USAGE (Data Field: Hinge Angle)   :2501   */
    0x15, 0x00,                   /* LOGICAL_MINIMUM (0)                       */
    0x27, 0xA0, 0x8C, 0x00, 0x00, /* LOGICAL_MAXIMUM (36000)                   */
    0x75, 0x10,                   /* REPORT_SIZE (16)                          */
    0x95, 0x01,                   /* REPORT_COUNT (1)                          */
    0x55, 0x0E,                   /* UNIT_EXPONENT (-2)                        */
    0x81, 0x02,                   /* INPUT (Data,Var,Abs)                      */

    0xC0 /* END_COLLECTION                                                     */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(ntasi_las_hid_report_descriptor) == NTASI_LAS_HID_DESCRIPTOR_LEN,
               "the HID report descriptor length moved; VHF is handed a fixed "
               "length and a stale constant produces a truncated collection");
#endif

/* -- descriptor accessors ------------------------------------------------ */

int ntasi_las_hid_descriptor(uint8_t *out, size_t capacity, size_t *out_length)
{
    size_t i;

    if (out == NULL || out_length == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (capacity < sizeof(ntasi_las_hid_report_descriptor))
        return NTASI_LAS_ERR_CAPACITY;

    for (i = 0; i < sizeof(ntasi_las_hid_report_descriptor); i++)
        out[i] = ntasi_las_hid_report_descriptor[i];

    *out_length = sizeof(ntasi_las_hid_report_descriptor);
    return NTASI_LAS_OK;
}

const uint8_t *ntasi_las_hid_descriptor_bytes(size_t *out_length)
{
    if (out_length != NULL)
        *out_length = sizeof(ntasi_las_hid_report_descriptor);
    return ntasi_las_hid_report_descriptor;
}

/* -- little-endian helpers ----------------------------------------------- */

static void ntasi_las_put_u16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)(value & 0xffu);
    out[1] = (uint8_t)((value >> 8) & 0xffu);
}

static uint16_t ntasi_las_get_u16(const uint8_t *in)
{
    return (uint16_t)((uint16_t)in[0] | ((uint16_t)in[1] << 8));
}

static void ntasi_las_put_u32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)(value & 0xffu);
    out[1] = (uint8_t)((value >> 8) & 0xffu);
    out[2] = (uint8_t)((value >> 16) & 0xffu);
    out[3] = (uint8_t)((value >> 24) & 0xffu);
}

static uint32_t ntasi_las_get_u32(const uint8_t *in)
{
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) |
           ((uint32_t)in[3] << 24);
}

/* -- input report -------------------------------------------------------- */

int ntasi_las_hid_pack_input(const struct ntasi_las_hid_input *input, uint8_t *out,
                             size_t capacity, size_t *out_length)
{
    if (input == NULL || out == NULL || out_length == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (capacity < NTASI_LAS_HID_INPUT_REPORT_LEN)
        return NTASI_LAS_ERR_CAPACITY;

    if ((uint32_t)input->state > (uint32_t)NTASI_LAS_STATE_ERROR)
        return NTASI_LAS_ERR_ARGUMENT;
    if ((uint32_t)input->event > (uint32_t)NTASI_LAS_EVENT_CHANGE_SENSITIVITY)
        return NTASI_LAS_ERR_ARGUMENT;
    if (input->centidegrees < 0 || input->centidegrees > NTASI_LAS_MAX_CENTIDEGREES)
        return NTASI_LAS_ERR_RANGE;

    out[0] = (uint8_t)NTASI_LAS_HID_REPORT_ID_INPUT;
    out[1] = (uint8_t)input->state;
    out[2] = (uint8_t)input->event;
    ntasi_las_put_u16(&out[3], (uint16_t)input->centidegrees);

    *out_length = NTASI_LAS_HID_INPUT_REPORT_LEN;
    return NTASI_LAS_OK;
}

int ntasi_las_hid_input_from_sample(const struct ntasi_las_sensor *sensor,
                                    const struct ntasi_las_sample *sample,
                                    struct ntasi_las_hid_input *out)
{
    if (sensor == NULL || sample == NULL || out == NULL)
        return NTASI_LAS_ERR_ARGUMENT;

    out->state = sensor->state;
    out->event = sample->event;
    out->centidegrees = sample->centidegrees;
    return NTASI_LAS_OK;
}

/* -- feature report ------------------------------------------------------ */

int ntasi_las_hid_feature_from_sensor(const struct ntasi_las_sensor *sensor,
                                      struct ntasi_las_hid_feature *out)
{
    if (sensor == NULL || out == NULL)
        return NTASI_LAS_ERR_ARGUMENT;

    /*
     * The lid is part of the chassis; there is no sense in which this sensor
     * could be attached or external.  Reported as PC_INTEGRATED unconditionally.
     */
    out->connection = NTASI_LAS_CONNECTION_PC_INTEGRATED;
    out->reporting = sensor->reporting;
    out->power = sensor->power;
    out->status = sensor->state;
    out->report_interval_ms = sensor->report_interval_ms;
    out->change_sensitivity_centi = (uint16_t)sensor->change_sensitivity_centi;
    out->maximum_centidegrees = (uint16_t)NTASI_LAS_MAX_CENTIDEGREES;
    out->minimum_centidegrees = 0;
    return NTASI_LAS_OK;
}

int ntasi_las_hid_pack_feature(const struct ntasi_las_hid_feature *feature,
                               uint8_t *out, size_t capacity, size_t *out_length)
{
    if (feature == NULL || out == NULL || out_length == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (capacity < NTASI_LAS_HID_FEATURE_REPORT_LEN)
        return NTASI_LAS_ERR_CAPACITY;

    if ((uint32_t)feature->connection > (uint32_t)NTASI_LAS_CONNECTION_PC_EXTERNAL)
        return NTASI_LAS_ERR_ARGUMENT;
    if ((uint32_t)feature->reporting >
        (uint32_t)NTASI_LAS_REPORTING_WAKE_THRESHOLD_EVENTS)
        return NTASI_LAS_ERR_ARGUMENT;
    if ((uint32_t)feature->power > (uint32_t)NTASI_LAS_POWER_D4_OFF)
        return NTASI_LAS_ERR_ARGUMENT;
    if ((uint32_t)feature->status > (uint32_t)NTASI_LAS_STATE_ERROR)
        return NTASI_LAS_ERR_ARGUMENT;
    if (feature->change_sensitivity_centi > NTASI_LAS_SENSITIVITY_MAX_CENTI)
        return NTASI_LAS_ERR_RANGE;
    if (feature->maximum_centidegrees > NTASI_LAS_MAX_CENTIDEGREES ||
        feature->minimum_centidegrees > NTASI_LAS_MAX_CENTIDEGREES)
        return NTASI_LAS_ERR_RANGE;

    out[0] = (uint8_t)NTASI_LAS_HID_REPORT_ID_FEATURE;
    out[1] = (uint8_t)feature->connection;
    out[2] = (uint8_t)feature->reporting;
    out[3] = (uint8_t)feature->power;
    out[4] = (uint8_t)feature->status;
    ntasi_las_put_u32(&out[5], feature->report_interval_ms);
    ntasi_las_put_u16(&out[9], feature->change_sensitivity_centi);
    ntasi_las_put_u16(&out[11], feature->maximum_centidegrees);
    ntasi_las_put_u16(&out[13], feature->minimum_centidegrees);

    *out_length = NTASI_LAS_HID_FEATURE_REPORT_LEN;
    return NTASI_LAS_OK;
}

int ntasi_las_hid_parse_feature(const uint8_t *in, size_t length,
                                struct ntasi_las_hid_feature *out)
{
    struct ntasi_las_hid_feature parsed;

    if (in == NULL || out == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (length < NTASI_LAS_HID_FEATURE_REPORT_LEN)
        return NTASI_LAS_ERR_MALFORMED;
    if (in[0] != (uint8_t)NTASI_LAS_HID_REPORT_ID_FEATURE)
        return NTASI_LAS_ERR_MISMATCH;

    if (in[1] > (uint8_t)NTASI_LAS_CONNECTION_PC_EXTERNAL)
        return NTASI_LAS_ERR_MALFORMED;
    if (in[2] > (uint8_t)NTASI_LAS_REPORTING_WAKE_THRESHOLD_EVENTS)
        return NTASI_LAS_ERR_MALFORMED;
    if (in[3] > (uint8_t)NTASI_LAS_POWER_D4_OFF)
        return NTASI_LAS_ERR_MALFORMED;
    if (in[4] > (uint8_t)NTASI_LAS_STATE_ERROR)
        return NTASI_LAS_ERR_MALFORMED;

    parsed.connection = (enum ntasi_las_connection_type)in[1];
    parsed.reporting = (enum ntasi_las_reporting_state)in[2];
    parsed.power = (enum ntasi_las_power_state)in[3];
    parsed.status = (enum ntasi_las_sensor_state)in[4];
    parsed.report_interval_ms = ntasi_las_get_u32(&in[5]);
    parsed.change_sensitivity_centi = ntasi_las_get_u16(&in[9]);
    parsed.maximum_centidegrees = ntasi_las_get_u16(&in[11]);
    parsed.minimum_centidegrees = ntasi_las_get_u16(&in[13]);

    if (parsed.report_interval_ms > NTASI_LAS_REPORT_INTERVAL_MAX_MS)
        return NTASI_LAS_ERR_RANGE;
    if (parsed.change_sensitivity_centi > NTASI_LAS_SENSITIVITY_MAX_CENTI)
        return NTASI_LAS_ERR_RANGE;

    *out = parsed;
    return NTASI_LAS_OK;
}

int ntasi_las_hid_apply_feature(struct ntasi_las_sensor *sensor,
                                const struct ntasi_las_hid_feature *feature)
{
    if (sensor == NULL || feature == NULL)
        return NTASI_LAS_ERR_ARGUMENT;

    /*
     * Validate everything before writing anything.  A host that sets a valid
     * reporting state and an invalid interval in the same report must not end
     * up with the first applied and the second rejected.
     */
    if ((uint32_t)feature->reporting >
        (uint32_t)NTASI_LAS_REPORTING_WAKE_THRESHOLD_EVENTS)
        return NTASI_LAS_ERR_ARGUMENT;
    if ((uint32_t)feature->power > (uint32_t)NTASI_LAS_POWER_D4_OFF)
        return NTASI_LAS_ERR_ARGUMENT;
    if (feature->report_interval_ms > NTASI_LAS_REPORT_INTERVAL_MAX_MS)
        return NTASI_LAS_ERR_RANGE;
    if (feature->change_sensitivity_centi > NTASI_LAS_SENSITIVITY_MAX_CENTI)
        return NTASI_LAS_ERR_RANGE;

    sensor->reporting = feature->reporting;
    sensor->power = feature->power;
    sensor->report_interval_ms = feature->report_interval_ms;
    sensor->change_sensitivity_centi = feature->change_sensitivity_centi;

    /*
     * `status`, `maximum` and `minimum` describe the sensor and are not
     * settable.  The sensor's own state is owned by the transport: a host
     * cannot declare the coprocessor READY.
     */
    return NTASI_LAS_OK;
}
