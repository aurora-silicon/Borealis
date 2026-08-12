/* SPDX-License-Identifier: GPL-2.0-only */

#include "../AppleTrackpadPrecision.h"
#include "../AppleHidReport.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
Write16(uint8_t *Data, size_t Offset, int16_t Value)
{
    uint16_t encoded = (uint16_t)Value;

    Data[Offset] = (uint8_t)encoded;
    Data[Offset + 1] = (uint8_t)(encoded >> 8);
}

static uint16_t
Read16(const uint8_t *Data)
{
    return (uint16_t)((uint16_t)Data[0] | ((uint16_t)Data[1] << 8));
}

static uint32_t
Read32(const uint8_t *Data)
{
    return (uint32_t)Data[0] | ((uint32_t)Data[1] << 8) |
        ((uint32_t)Data[2] << 16) | ((uint32_t)Data[3] << 24);
}

static void
Write32(uint8_t *Data, size_t Offset, uint32_t Value)
{
    Data[Offset] = (uint8_t)Value;
    Data[Offset + 1] = (uint8_t)(Value >> 8);
    Data[Offset + 2] = (uint8_t)(Value >> 16);
    Data[Offset + 3] = (uint8_t)(Value >> 24);
}

static size_t
MakeReport(uint8_t *Report, const int16_t *Coordinates, size_t Count,
           uint8_t Buttons)
{
    size_t length = 46U + Count * 30U;
    size_t index;

    memset(Report, 0, length);
    Report[0] = 2;
    Report[30] = (uint8_t)Count;
    Report[31] = Buttons;
    for (index = 0; index < Count; index++) {
        size_t finger = 46U + index * 30U;

        Write16(Report, finger + 4U, Coordinates[index * 2U]);
        Write16(Report, finger + 6U, Coordinates[index * 2U + 1U]);
        Write16(Report, finger + 18U, 10);
    }
    return length;
}

static size_t
MakeMtpReport(uint8_t *Report, int IncludeReportId,
              const int16_t *Coordinates, size_t Count, uint8_t Buttons)
{
    size_t prefix = IncludeReportId ? 1U : 0U;
    size_t length = prefix + 38U + Count * 30U;
    size_t index;

    memset(Report, 0, length);
    if (IncludeReportId)
        Report[0] = 0x75U;
    Report[prefix + 22U] = (uint8_t)Count;
    Report[prefix + 23U] = Buttons;
    for (index = 0; index < Count; index++) {
        size_t finger = prefix + 38U + index * 30U;

        Write16(Report, finger + 4U, Coordinates[index * 2U]);
        Write16(Report, finger + 6U, Coordinates[index * 2U + 1U]);
        Write16(Report, finger + 18U, 10);
    }
    return length;
}

static void
TestContactsAndRelease(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 5U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t first[] = { -5900, 7400, 6500, -200 };
    const int16_t reordered[] = { 6400, -100, -5800, 7300 };
    const int16_t one[] = { -5700, 7200 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeReport(apple, first, 2, 1);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 100,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[0] == APPLE_TRACKPAD_PRECISION_REPORT_ID);
    assert(report[1] == 0x03);
    assert(Read32(report + 2) == 0U);
    assert(Read16(report + 6) == 0 && Read16(report + 8) == 0);
    assert(report[10] == 0x03 && Read32(report + 11) == 1U);
    assert(Read16(report + 15) == 32767 && Read16(report + 17) == 32767);
    assert(Read16(report + 46) == 100 && report[48] == 2 && report[49] == 1);

    length = MakeReport(apple, reordered, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 110,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(Read32(report + 2) == 0U && (report[1] & 3U) == 3U);
    assert(Read32(report + 11) == 1U && (report[10] & 3U) == 3U);

    length = MakeReport(apple, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 120,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 2);
    assert((report[1] & 3U) == 3U);
    assert((report[10] & 3U) == 0U);

    length = MakeReport(apple, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 130,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1 && (report[1] & 3U) == 0U);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, length, 140,
                                           report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 0);
}

static void
TestFeatures(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t report[257];
    size_t length = 0;

    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 3 && report[0] == 2 && report[1] == 5 &&
           report[2] == 0);
    assert(AppleTrackpadPrecisionGetFeature(
               &state, APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID,
               report, sizeof(report), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == 257 && report[0] == 3 && report[1] == 0xfc &&
           report[256] == 0xc2);

    report[0] = APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID;
    report[1] = 3;
    assert(AppleTrackpadPrecisionSetFeature(
               &state, report[0], report, 2) == AppleTrackpadPrecisionSuccess);
    assert(state.InputMode == 3);
    report[0] = APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID;
    report[1] = 1;
    assert(AppleTrackpadPrecisionSetFeature(
               &state, report[0], report, 2) == AppleTrackpadPrecisionSuccess);
    assert(state.SurfaceEnabled == 1 && state.ButtonEnabled == 0);
}

static void
TestMtpFraming(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[1U + 38U + 2U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t contacts[] = { -5900, 7400, 6500, -200 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeMtpReport(apple, 0, contacts, 2, 1);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 77, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[0] == APPLE_TRACKPAD_PRECISION_REPORT_ID);
    assert(report[48] == 2 && report[49] == 1);
    assert(Read16(report + 6) == 0 && Read16(report + 8) == 0);
    assert(Read16(report + 15) == 32767 && Read16(report + 17) == 32767);

    AppleTrackpadPrecisionReset(&state);
    length = MakeMtpReport(apple, 1, contacts, 2, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 88, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 2 && report[49] == 0);
    apple[0] = 0x74U;
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 99, report) ==
           AppleTrackpadPrecisionInvalidReport);
}

static void
TestTapToClickFallback(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[38U + 2U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t one[] = { 100, 200 };
    const int16_t moved[] = { INT16_MAX, INT16_MIN };
    const int16_t two[] = { 100, 200, 300, 400 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    AppleTrackpadPrecisionConfigureTap(&state, 1, 2200, 250, 0);
    length = MakeMtpReport(apple, 0, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 1000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 2000, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 1U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 1 &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    length = MakeMtpReport(apple, 0, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 3000, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, moved, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 3100, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 3200, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    length = MakeMtpReport(apple, 0, two, 2, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 4000, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 4100, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);

    AppleTrackpadPrecisionConfigureTap(&state, 1, 2200, 250, 1);
    length = MakeMtpReport(apple, 0, one, 1, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 5000, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeMtpReport(apple, 0, NULL, 0, 0);
    assert(AppleTrackpadPrecisionTranslateMtp(
               &state, apple, length, 5100, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[49] == 0U &&
           AppleTrackpadPrecisionTakeTapRelease(&state) == 0);
}

static void
TestExtremeCoordinateTracking(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t minimum[] = { INT16_MIN, INT16_MIN };
    const int16_t maximum[] = { INT16_MAX, INT16_MAX };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeReport(apple, minimum, 1, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 1, report) ==
           AppleTrackpadPrecisionSuccess);
    length = MakeReport(apple, maximum, 1, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 2, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(report[48] == 1U && Read32(report + 2) == 0U);
}

static void
TestMinimumCostContactAssignment(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46U + 2U * 30U];
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    const int16_t initial[] = { 0, 0, 10, 0 };
    const int16_t next[] = { -100, 0, 6, 0 };
    size_t length;

    AppleTrackpadPrecisionReset(&state);
    length = MakeReport(apple, initial, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 1, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.Slots[0].RawX == 0 && state.Slots[1].RawX == 10);

    /*
     * A greedy slot-0-first matcher chooses 6 for slot 0 and strands -100
     * on slot 1.  The global minimum preserves the lower-total-motion
     * assignment: slot 0 -> -100 and slot 1 -> 6.
     */
    length = MakeReport(apple, next, 2, 0);
    assert(AppleTrackpadPrecisionTranslate(
               &state, apple, length, 2, report) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.Slots[0].RawX == -100 && state.Slots[1].RawX == 6);
    assert(Read32(report + 2) == 0U && Read32(report + 11) == 1U);
}

static void
TestDimensions(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t dimensions[17] = { APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID };
    uint8_t descriptor[APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH];
    size_t descriptorLength = 0;
    size_t index;
    size_t patchedX = 0;
    size_t patchedY = 0;

    Write32(dimensions, 1, 15000);
    Write32(dimensions, 5, 9000);
    Write16(dimensions, 9, -7000);
    Write16(dimensions, 11, -500);
    Write16(dimensions, 13, 7000);
    Write16(dimensions, 15, 8000);
    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionSetDimensions(
               &state, dimensions, sizeof(dimensions)) ==
           AppleTrackpadPrecisionSuccess);
    assert(state.WidthHundredthsMm == 15000 &&
           state.HeightHundredthsMm == 9000 && state.RawMinX == -7000 &&
           state.RawMaxY == 8000);
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, descriptor, sizeof(descriptor), &descriptorLength) ==
           AppleTrackpadPrecisionSuccess);
    assert(descriptorLength == AppleTrackpadPrecisionDescriptorLength);
    for (index = 0; index + 6U < descriptorLength; index++) {
        if (descriptor[index] == 0x09 && descriptor[index + 1] == 0x30 &&
            descriptor[index + 2] == 0x35 && descriptor[index + 4] == 0x46) {
            assert(Read16(descriptor + index + 5) == 591);
            patchedX++;
        } else if (descriptor[index] == 0x09 &&
                   descriptor[index + 1] == 0x31 &&
                   descriptor[index + 2] == 0x46) {
            assert(Read16(descriptor + index + 3) == 354);
            patchedY++;
        }
    }
    assert(patchedX == APPLE_TRACKPAD_PRECISION_MAX_CONTACTS);
    assert(patchedY == APPLE_TRACKPAD_PRECISION_MAX_CONTACTS);

    /* A corrupt device response must preserve the usable fallback geometry. */
    AppleTrackpadPrecisionReset(&state);
    Write32(dimensions, 1, UINT32_MAX);
    assert(AppleTrackpadPrecisionSetDimensions(
               &state, dimensions, sizeof(dimensions)) ==
           AppleTrackpadPrecisionInvalidReport);
    assert(state.WidthHundredthsMm == 13000U &&
           state.HeightHundredthsMm == 8100U &&
           state.RawMinX == -5900 && state.RawMaxY == 7400);
}

static void
TestDescriptorInputLayouts(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    APPLE_HID_INPUT_LAYOUT layout;
    uint8_t descriptor[APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH];
    size_t descriptorLength = 0;

    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, descriptor, sizeof(descriptor), &descriptorLength) ==
           AppleTrackpadPrecisionSuccess);
    assert(AppleHidBuildInputLayout(
               descriptor, descriptorLength, &layout) ==
           AppleHidReportSuccess);
    assert(layout.UsesReportIds == 1);
    assert(layout.ReportSeen[APPLE_TRACKPAD_PRECISION_REPORT_ID] == 1U);
    assert(layout.ReportBits[APPLE_TRACKPAD_PRECISION_REPORT_ID] == 392U);
    /*
     * The mouse collection contributes a second input report: two button
     * bits plus six of padding, then 8-bit relative X and Y.  Checked with
     * an independent descriptor parser so a hand-written item stream cannot
     * quietly disagree with what Windows will compute.
     */
    assert(layout.ReportSeen[APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID] == 1U);
    assert(layout.ReportBits[APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID] == 24U);
}

static void
TestValidation(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t apple[46] = { 0 };
    uint8_t report[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];

    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionTranslate(&state, apple, sizeof(apple), 0,
                                           report) ==
           AppleTrackpadPrecisionInvalidReport);
    apple[0] = 2;
    apple[30] = 1;
    assert(AppleTrackpadPrecisionTranslate(&state, apple, sizeof(apple), 0,
                                           report) ==
           AppleTrackpadPrecisionInvalidReport);
}

/*
 * Windows only binds mouhid -- and so only ever draws a cursor -- when the
 * descriptor carries a top-level Generic Desktop/Mouse collection.  Shipping
 * the digitizer half alone delivered 864 contact reports on J813 with no
 * pointer on screen, so assert the collection is present and first.
 */
static void
TestMouseCollectionPresent(void)
{
    static const uint8_t expected[] = {
        0x05, 0x01, /* Usage Page (Generic Desktop) */
        0x09, 0x02, /* Usage (Mouse) */
        0xa1, 0x01, /* Collection (Application) */
        0x85, APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID,
    };
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t built[APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH];
    size_t length = 0;

    assert(AppleTrackpadPrecisionDescriptorLength > sizeof(expected));
    assert(memcmp(AppleTrackpadPrecisionDescriptor, expected,
                  sizeof(expected)) == 0);

    /* The dimension patcher must not disturb the mouse collection's X/Y. */
    AppleTrackpadPrecisionReset(&state);
    assert(AppleTrackpadPrecisionBuildDescriptor(
               &state, built, sizeof(built), &length) ==
           AppleTrackpadPrecisionSuccess);
    assert(length == AppleTrackpadPrecisionDescriptorLength);
    assert(memcmp(built, expected, sizeof(expected)) == 0);
}

static void
TestMouseModeAndReports(void)
{
    APPLE_TRACKPAD_PRECISION_STATE state;
    uint8_t precision[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    uint8_t mouse[APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_LENGTH];

    AppleTrackpadPrecisionReset(&state);
    /* A pad the host has not configured is in mouse mode. */
    assert(AppleTrackpadPrecisionMouseModeActive(&state));
    state.InputMode = APPLE_TRACKPAD_PRECISION_INPUT_MODE_MULTITOUCH;
    assert(!AppleTrackpadPrecisionMouseModeActive(&state));
    state.InputMode = APPLE_TRACKPAD_PRECISION_INPUT_MODE_MOUSE;

    memset(precision, 0, sizeof(precision));
    precision[0] = APPLE_TRACKPAD_PRECISION_REPORT_ID;
    precision[1] = 0x03;      /* contact 0: confidence + tip switch */
    precision[6] = 0x00;      /* X = 0x1000 */
    precision[7] = 0x10;
    precision[8] = 0x00;      /* Y = 0x1000 */
    precision[9] = 0x10;
    precision[48] = 1;

    /* The first frame of a touch establishes an origin and moves nothing. */
    assert(AppleTrackpadPrecisionBuildMouseReport(&state, precision, mouse) ==
           AppleTrackpadPrecisionSuccess);
    assert(mouse[0] == APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID);
    assert(mouse[2] == 0 && mouse[3] == 0);

    /* A 0x100 step scales down by 16 to 16 counts of pointer travel. */
    precision[6] = 0x00;
    precision[7] = 0x11;
    assert(AppleTrackpadPrecisionBuildMouseReport(&state, precision, mouse) ==
           AppleTrackpadPrecisionSuccess);
    assert((int8_t)mouse[2] == 16);
    assert((int8_t)mouse[3] == 0);

    /* Motion below one step is carried, not discarded. */
    AppleTrackpadPrecisionReset(&state);
    memset(precision, 0, sizeof(precision));
    precision[0] = APPLE_TRACKPAD_PRECISION_REPORT_ID;
    precision[1] = 0x03;
    precision[48] = 1;
    assert(AppleTrackpadPrecisionBuildMouseReport(&state, precision, mouse) ==
           AppleTrackpadPrecisionSuccess);
    {
        int total = 0;
        int frame;

        for (frame = 1; frame <= 16; frame++) {
            precision[6] = (uint8_t)frame; /* advance one raw unit a frame */
            precision[7] = 0x00;
            assert(AppleTrackpadPrecisionBuildMouseReport(
                       &state, precision, mouse) ==
                   AppleTrackpadPrecisionSuccess);
            total += (int8_t)mouse[2];
        }
        assert(total == 1); /* 16 sub-step frames become exactly one count */
    }

    /* The button rides through, and lifting off stops tracking. */
    precision[49] = 1;
    assert(AppleTrackpadPrecisionBuildMouseReport(&state, precision, mouse) ==
           AppleTrackpadPrecisionSuccess);
    assert(mouse[1] == 1);
    memset(precision + 1, 0, APPLE_TRACKPAD_PRECISION_CONTACT_LENGTH);
    precision[48] = 0;
    precision[49] = 0;
    assert(AppleTrackpadPrecisionBuildMouseReport(&state, precision, mouse) ==
           AppleTrackpadPrecisionSuccess);
    assert(mouse[1] == 0 && mouse[2] == 0 && mouse[3] == 0);
    assert(state.MouseTracking == 0U);

    /* A report that is not a contact report is refused outright. */
    precision[0] = 0x7f;
    assert(AppleTrackpadPrecisionBuildMouseReport(&state, precision, mouse) ==
           AppleTrackpadPrecisionInvalidReport);
}

int
main(void)
{
    TestMouseCollectionPresent();
    TestMouseModeAndReports();
    TestContactsAndRelease();
    TestFeatures();
    TestMtpFraming();
    TestTapToClickFallback();
    TestExtremeCoordinateTracking();
    TestMinimumCostContactAssignment();
    TestDimensions();
    TestDescriptorInputLayouts();
    TestValidation();
    assert(AppleTrackpadPrecisionDescriptorLength > 300U);
    puts("AppleTrackpadPrecision tests passed");
    return 0;
}
