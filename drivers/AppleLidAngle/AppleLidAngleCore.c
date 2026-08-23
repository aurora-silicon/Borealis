/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleLidAngleCore.h"

/* -- the EPIC service ---------------------------------------------------- */

bool ntasi_las_service_name_matches(const char *name, size_t length)
{
    static const char expected[NTASI_LAS_SERVICE_NAME_LEN] = { 'l', 'a', 's' };
    size_t i;

    if (name == NULL || length != NTASI_LAS_SERVICE_NAME_LEN)
        return false;

    for (i = 0; i < NTASI_LAS_SERVICE_NAME_LEN; i++) {
        if (name[i] != expected[i])
            return false;
    }
    return true;
}

bool ntasi_las_is_fakehid_report(uint8_t category, uint16_t subtype)
{
    return category == NTASI_LAS_EPIC_CATEGORY_REPORT &&
           subtype == NTASI_LAS_EPIC_SUBTYPE_FAKEHID;
}

int ntasi_las_report_decode(const uint8_t *payload, size_t length,
                            struct ntasi_las_report *out)
{
    if (payload == NULL || out == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (length < NTASI_LAS_MIN_PAYLOAD_LEN)
        return NTASI_LAS_ERR_MALFORMED;

    out->kind = payload[0];
    out->raw_angle = payload[1];
    return NTASI_LAS_OK;
}

/* -- raw -> angle -------------------------------------------------------- */

void ntasi_las_scale_default(struct ntasi_las_scale *out)
{
    if (out == NULL)
        return;
    /*
     * NEEDS-HARDWARE: the "byte is whole degrees" hypothesis (see
     * AppleLidAngleCore.h, ntasi_las_scale).  The map is fully implemented and
     * registry-overridable; only these three constants await one lid-sweep to
     * confirm, via the observed_raw_min/observed_raw_max telemetry.
     */
    out->numerator = NTASI_LAS_CENTIDEGREES_PER_DEGREE;
    out->denominator = 1;
    out->offset_centidegrees = 0;
}

bool ntasi_las_scale_is_identity(const struct ntasi_las_scale *scale)
{
    if (scale == NULL)
        return false;
    return scale->numerator == NTASI_LAS_CENTIDEGREES_PER_DEGREE &&
           scale->denominator == 1 && scale->offset_centidegrees == 0;
}

int ntasi_las_scale_validate(const struct ntasi_las_scale *scale)
{
    int64_t low;
    int64_t high;

    if (scale == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (scale->denominator <= 0)
        return NTASI_LAS_ERR_ARGUMENT;
    if (scale->numerator < 0)
        return NTASI_LAS_ERR_ARGUMENT;

    /*
     * Bound the offset independently of the gain: an offset alone that cannot
     * land inside the representable range is a typo, not a calibration.
     */
    if (scale->offset_centidegrees < -NTASI_LAS_MAX_CENTIDEGREES ||
        scale->offset_centidegrees > NTASI_LAS_MAX_CENTIDEGREES)
        return NTASI_LAS_ERR_RANGE;

    /*
     * The whole 0..255 domain must not collapse onto a single clamp endpoint.
     * int64 throughout: the widest intermediate is 255 * INT32_MAX, which is
     * ~5.5e11 and cannot overflow.
     */
    low = (int64_t)scale->offset_centidegrees;
    high = ((int64_t)NTASI_LAS_RAW_MAX * (int64_t)scale->numerator) /
               (int64_t)scale->denominator +
           (int64_t)scale->offset_centidegrees;

    if (low >= NTASI_LAS_MAX_CENTIDEGREES && high >= NTASI_LAS_MAX_CENTIDEGREES)
        return NTASI_LAS_ERR_RANGE;
    if (low <= 0 && high <= 0)
        return NTASI_LAS_ERR_RANGE;

    return NTASI_LAS_OK;
}

int ntasi_las_raw_to_centidegrees(const struct ntasi_las_scale *scale, uint8_t raw,
                                  int32_t *out_centidegrees, bool *out_clamped)
{
    int64_t value;
    bool clamped = false;

    if (scale == NULL || out_centidegrees == NULL || out_clamped == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (scale->denominator <= 0)
        return NTASI_LAS_ERR_ARGUMENT;

    value = ((int64_t)raw * (int64_t)scale->numerator) / (int64_t)scale->denominator +
            (int64_t)scale->offset_centidegrees;

    if (value < 0) {
        value = 0;
        clamped = true;
    } else if (value > NTASI_LAS_MAX_CENTIDEGREES) {
        value = NTASI_LAS_MAX_CENTIDEGREES;
        clamped = true;
    }

    *out_centidegrees = (int32_t)value;
    *out_clamped = clamped;
    return NTASI_LAS_OK;
}

/* -- sensor state -------------------------------------------------------- */

void ntasi_las_sensor_init(struct ntasi_las_sensor *sensor)
{
    if (sensor == NULL)
        return;

    ntasi_las_scale_default(&sensor->scale);

    sensor->state = NTASI_LAS_STATE_NOT_AVAILABLE;
    sensor->reporting = NTASI_LAS_REPORTING_ALL_EVENTS;
    sensor->power = NTASI_LAS_POWER_D0_FULL;

    sensor->report_interval_ms = 0;
    sensor->change_sensitivity_centi = 0;

    sensor->have_sample = false;
    sensor->last_raw = 0;
    sensor->last_centidegrees = 0;
    sensor->last_publish_ms = 0;

    sensor->samples_received = 0;
    sensor->samples_published = 0;
    sensor->samples_malformed = 0;
    sensor->samples_clamped = 0;
    sensor->observed_raw_min = 0;
    sensor->observed_raw_max = 0;
    sensor->observed_any = false;
}

int ntasi_las_sensor_set_state(struct ntasi_las_sensor *sensor,
                               enum ntasi_las_sensor_state state)
{
    if (sensor == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if ((uint32_t)state > (uint32_t)NTASI_LAS_STATE_ERROR)
        return NTASI_LAS_ERR_ARGUMENT;
    sensor->state = state;
    return NTASI_LAS_OK;
}

int ntasi_las_sensor_set_reporting(struct ntasi_las_sensor *sensor, uint32_t selector)
{
    if (sensor == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (selector > (uint32_t)NTASI_LAS_REPORTING_WAKE_THRESHOLD_EVENTS)
        return NTASI_LAS_ERR_ARGUMENT;
    sensor->reporting = (enum ntasi_las_reporting_state)selector;
    return NTASI_LAS_OK;
}

int ntasi_las_sensor_set_power(struct ntasi_las_sensor *sensor, uint32_t selector)
{
    if (sensor == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (selector > (uint32_t)NTASI_LAS_POWER_D4_OFF)
        return NTASI_LAS_ERR_ARGUMENT;
    sensor->power = (enum ntasi_las_power_state)selector;
    return NTASI_LAS_OK;
}

int ntasi_las_sensor_set_report_interval(struct ntasi_las_sensor *sensor,
                                         uint32_t interval_ms)
{
    if (sensor == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (interval_ms > NTASI_LAS_REPORT_INTERVAL_MAX_MS)
        return NTASI_LAS_ERR_RANGE;
    sensor->report_interval_ms = interval_ms;
    return NTASI_LAS_OK;
}

int ntasi_las_sensor_set_sensitivity(struct ntasi_las_sensor *sensor,
                                     uint32_t sensitivity_centi)
{
    if (sensor == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (sensitivity_centi > NTASI_LAS_SENSITIVITY_MAX_CENTI)
        return NTASI_LAS_ERR_RANGE;
    sensor->change_sensitivity_centi = sensitivity_centi;
    return NTASI_LAS_OK;
}

int ntasi_las_sensor_set_scale(struct ntasi_las_sensor *sensor,
                               const struct ntasi_las_scale *scale)
{
    int status;

    if (sensor == NULL || scale == NULL)
        return NTASI_LAS_ERR_ARGUMENT;

    status = ntasi_las_scale_validate(scale);
    if (status != NTASI_LAS_OK)
        return status;

    sensor->scale = *scale;
    return NTASI_LAS_OK;
}

void ntasi_las_sensor_note_malformed(struct ntasi_las_sensor *sensor)
{
    if (sensor == NULL)
        return;
    sensor->samples_malformed++;
}

static uint32_t ntasi_las_abs_difference(int32_t left, int32_t right)
{
    int64_t difference = (int64_t)left - (int64_t)right;

    if (difference < 0)
        difference = -difference;
    return (uint32_t)difference;
}

int ntasi_las_sensor_ingest(struct ntasi_las_sensor *sensor,
                            const struct ntasi_las_report *report, uint64_t now_ms,
                            struct ntasi_las_sample *out)
{
    int32_t centidegrees = 0;
    bool clamped = false;
    int status;

    if (sensor == NULL || report == NULL || out == NULL)
        return NTASI_LAS_ERR_ARGUMENT;

    out->publish = false;
    out->centidegrees = sensor->last_centidegrees;
    out->raw = report->raw_angle;
    out->clamped = false;
    out->event = NTASI_LAS_EVENT_DATA_UPDATED;

    status = ntasi_las_raw_to_centidegrees(&sensor->scale, report->raw_angle,
                                           &centidegrees, &clamped);
    if (status != NTASI_LAS_OK)
        return status;

    sensor->samples_received++;
    if (clamped)
        sensor->samples_clamped++;

    if (!sensor->observed_any) {
        sensor->observed_raw_min = report->raw_angle;
        sensor->observed_raw_max = report->raw_angle;
        sensor->observed_any = true;
    } else {
        if (report->raw_angle < sensor->observed_raw_min)
            sensor->observed_raw_min = report->raw_angle;
        if (report->raw_angle > sensor->observed_raw_max)
            sensor->observed_raw_max = report->raw_angle;
    }

    out->centidegrees = centidegrees;
    out->clamped = clamped;

    /* Rule 1: the host asked for nothing, or the sensor is powered off. */
    if (sensor->reporting == NTASI_LAS_REPORTING_NO_EVENTS ||
        sensor->power == NTASI_LAS_POWER_D4_OFF)
        return NTASI_LAS_OK;

    if (sensor->have_sample) {
        /* Rule 3: below the operator's change threshold. */
        if (sensor->change_sensitivity_centi != 0 &&
            ntasi_las_abs_difference(centidegrees, sensor->last_centidegrees) <
                sensor->change_sensitivity_centi)
            return NTASI_LAS_OK;

        /*
         * Rule 4: inside the minimum interval.  Subtraction is done on
         * unsigned 64-bit values that only ever move forward; a caller that
         * hands back a smaller `now_ms` than last time would wrap, so the
         * backwards case is treated as "the clock restarted" and publishes.
         */
        if (sensor->report_interval_ms != 0 && now_ms >= sensor->last_publish_ms &&
            (now_ms - sensor->last_publish_ms) < (uint64_t)sensor->report_interval_ms)
            return NTASI_LAS_OK;
    }

    out->publish = true;
    sensor->have_sample = true;
    sensor->last_raw = report->raw_angle;
    sensor->last_centidegrees = centidegrees;
    sensor->last_publish_ms = now_ms;
    sensor->samples_published++;
    return NTASI_LAS_OK;
}

/* -- the announced-service name table ------------------------------------ */

void ntasi_las_name_table_init(struct ntasi_las_name_table *table)
{
    size_t slot;
    size_t i;

    if (table == NULL)
        return;

    for (slot = 0; slot < NTASI_LAS_ANNOUNCE_NAME_SLOTS; slot++) {
        for (i = 0; i < NTASI_LAS_ANNOUNCE_NAME_MAX; i++)
            table->names[slot][i] = '\0';
    }
    table->count = 0;
    table->dropped = 0;
}

/*
 * Compare a candidate against a stored slot.  The slot is NUL-padded to the
 * full wire width, so a match requires every byte past `length` to be NUL --
 * otherwise "las" would match a stored "lasagne".
 */
static bool ntasi_las_name_slot_equals(const char *slot, const char *name, size_t length)
{
    size_t i;

    for (i = 0; i < length; i++) {
        if (slot[i] != name[i])
            return false;
    }
    for (; i < NTASI_LAS_ANNOUNCE_NAME_MAX; i++) {
        if (slot[i] != '\0')
            return false;
    }
    return true;
}

bool ntasi_las_name_table_contains(const struct ntasi_las_name_table *table,
                                   const char *name, size_t length)
{
    uint32_t slot;

    if (table == NULL || name == NULL)
        return false;
    if (length == 0 || length > NTASI_LAS_ANNOUNCE_NAME_MAX)
        return false;

    for (slot = 0; slot < table->count; slot++) {
        if (ntasi_las_name_slot_equals(table->names[slot], name, length))
            return true;
    }
    return false;
}

int ntasi_las_name_table_record(struct ntasi_las_name_table *table, const char *name,
                                size_t length)
{
    size_t i;

    if (table == NULL || name == NULL)
        return NTASI_LAS_ERR_ARGUMENT;
    if (length == 0 || length > NTASI_LAS_ANNOUNCE_NAME_MAX)
        return NTASI_LAS_ERR_MALFORMED;

    /* A re-announcement is normal and must not consume a slot. */
    if (ntasi_las_name_table_contains(table, name, length))
        return NTASI_LAS_OK;

    if (table->count >= NTASI_LAS_ANNOUNCE_NAME_SLOTS) {
        /*
         * Counted rather than ignored: a full table means this machine
         * announces more services than anyone expected, which is itself the
         * answer to the question the table exists to ask.
         */
        table->dropped++;
        return NTASI_LAS_ERR_CAPACITY;
    }

    for (i = 0; i < length; i++)
        table->names[table->count][i] = name[i];
    for (; i < NTASI_LAS_ANNOUNCE_NAME_MAX; i++)
        table->names[table->count][i] = '\0';
    table->count++;
    return NTASI_LAS_OK;
}
