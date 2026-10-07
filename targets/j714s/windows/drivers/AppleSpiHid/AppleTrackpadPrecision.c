/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Apple report fields and fallback sensor bounds come from Asahi Linux's
 * public drivers/hid/hid-magicmouse.c. The synthetic HID contract follows
 * Microsoft's public Windows Precision Touchpad sample descriptor and
 * protocol documentation.
 */

#include "AppleTrackpadPrecision.h"

#include <string.h>

#define APPLE_TRACKPAD_SPI_REPORT_ID 0x02U
#define APPLE_TRACKPAD_SPI_HEADER_LENGTH 46U
#define APPLE_TRACKPAD_MTP_REPORT_ID 0x75U
#define APPLE_TRACKPAD_MTP_HEADER_LENGTH 38U
#define APPLE_TRACKPAD_FINGER_LENGTH 30U
#define APPLE_TRACKPAD_SPI_FINGER_COUNT_OFFSET 30U
#define APPLE_TRACKPAD_SPI_BUTTONS_OFFSET 31U
#define APPLE_TRACKPAD_SPI_FIRST_FINGER_OFFSET 46U
#define APPLE_TRACKPAD_MTP_FINGER_COUNT_OFFSET 22U
#define APPLE_TRACKPAD_MTP_BUTTONS_OFFSET 23U
#define APPLE_TRACKPAD_MTP_FIRST_FINGER_OFFSET 38U
#define APPLE_TRACKPAD_FINGER_X_OFFSET 4U
#define APPLE_TRACKPAD_FINGER_Y_OFFSET 6U
#define APPLE_TRACKPAD_FINGER_TOUCH_MAJOR_OFFSET 18U
#define APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS 16U
#define APPLE_TRACKPAD_FALLBACK_WIDTH_HUNDREDTHS_MM 13000U
#define APPLE_TRACKPAD_FALLBACK_HEIGHT_HUNDREDTHS_MM 8100U
#define APPLE_TRACKPAD_FALLBACK_RAW_MIN_X (-5900)
#define APPLE_TRACKPAD_FALLBACK_RAW_MAX_X 6500
#define APPLE_TRACKPAD_FALLBACK_RAW_MIN_Y (-200)
#define APPLE_TRACKPAD_FALLBACK_RAW_MAX_Y 7400
#define APPLE_TRACKPAD_LOGICAL_MAX 32767U

#define PTP_CONTACT_COLLECTION                                                \
    0x09, 0x22,       /* Usage (Finger) */                                   \
    0xa1, 0x02,       /* Collection (Logical) */                             \
    0x05, 0x0d,       /* Usage Page (Digitizers) */                          \
    0x15, 0x00, 0x25, 0x01,                                                  \
    0x09, 0x47, 0x09, 0x42, /* Confidence, Tip Switch */                     \
    0x75, 0x01, 0x95, 0x02, 0x81, 0x02,                                     \
    0x75, 0x01, 0x95, 0x06, 0x81, 0x03, /* six padding bits */               \
    0x09, 0x51,       /* Contact Identifier */                              \
    0x27, 0xff, 0xff, 0xff, 0xff, 0x75, 0x20, 0x95, 0x01, 0x81, 0x02,         \
    0x05, 0x01,       /* Usage Page (Generic Desktop) */                     \
    0x15, 0x00, 0x26, 0xff, 0x7f,                                           \
    0x75, 0x10, 0x95, 0x01,                                                  \
    0x55, 0x0e, 0x65, 0x13, /* hundredths of an inch */                      \
    0x09, 0x30, 0x35, 0x00, 0x46, 0x00, 0x02, 0x81, 0x02, /* X, 5.12 in */  \
    0x09, 0x31, 0x46, 0x3f, 0x01, 0x81, 0x02, /* Y, 3.19 in */              \
    0xc0

/*
 * The mouse collection is not optional decoration.
 *
 * Windows derives a HID device's compatible IDs from its *top-level*
 * collections, and only a Generic Desktop/Mouse collection produces
 * HID_DEVICE_SYSTEM_MOUSE -- the ID that mouhid, and through it mouclass,
 * binds to.  A descriptor carrying the digitizer half alone is a perfectly
 * valid HID device that no pointer driver will ever attach to, so the reports
 * are delivered and silently discarded and no cursor is ever drawn.  Measured
 * on J813: 864 contact reports accepted by VHF with no cursor on screen.
 *
 * Microsoft's Precision Touchpad specification requires both collections for
 * exactly this reason.  A conformant pad also starts in mouse mode and only
 * switches to contact reports once the host writes Input Mode -- which the
 * host will not do until it has recognised the device, which it cannot do
 * without this collection.
 */
#define PTP_MOUSE_COLLECTION                                                  \
    0x05, 0x01,       /* Usage Page (Generic Desktop) */                     \
    0x09, 0x02,       /* Usage (Mouse) */                                    \
    0xa1, 0x01,       /* Collection (Application) */                         \
    0x85, APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID,                          \
    0x09, 0x01,       /* Usage (Pointer) */                                  \
    0xa1, 0x00,       /* Collection (Physical) */                            \
    0x05, 0x09,       /* Usage Page (Button) */                              \
    0x19, 0x01, 0x29, 0x02, /* Buttons 1..2 */                               \
    0x15, 0x00, 0x25, 0x01,                                                  \
    0x75, 0x01, 0x95, 0x02, 0x81, 0x02,                                      \
    0x75, 0x06, 0x95, 0x01, 0x81, 0x03, /* six padding bits */               \
    0x05, 0x01,       /* Usage Page (Generic Desktop) */                     \
    0x09, 0x30, 0x09, 0x31, /* X, Y */                                       \
    0x15, 0x81, 0x25, 0x7f, /* -127..127 */                                  \
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06, /* relative */                       \
    0xc0,                                                                    \
    0xc0

const uint8_t AppleTrackpadPrecisionDescriptor[] = {
    PTP_MOUSE_COLLECTION,

    0x05, 0x0d,       /* Usage Page (Digitizers) */
    0x09, 0x05,       /* Usage (Touch Pad) */
    0xa1, 0x01,       /* Collection (Application) */
    0x85, APPLE_TRACKPAD_PRECISION_REPORT_ID,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    PTP_CONTACT_COLLECTION,
    0x05, 0x0d,
    0x55, 0x0c,       /* Unit exponent (-4) */
    0x66, 0x01, 0x10, /* Unit (seconds) */
    0x47, 0xff, 0xff, 0x00, 0x00,
    0x27, 0xff, 0xff, 0x00, 0x00,
    0x75, 0x10, 0x95, 0x01,
    0x09, 0x56, 0x81, 0x02, /* Scan Time */
    0x09, 0x54, 0x25, 0x05, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x05, 0x09, 0x09, 0x01, /* Button 1 */
    0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
    0x55, 0x00, 0x65, 0x00, 0x35, 0x00, 0x45, 0x00,
    0x05, 0x0d,
    0x85, APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID,
    0x09, 0x55, 0x09, 0x59, /* Contact Count Maximum, Pad Type */
    0x75, 0x08, 0x95, 0x02, 0x25, 0x0f, 0xb1, 0x02,
    0x06, 0x00, 0xff,
    0x85, APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID,
    0x09, 0xc5, 0x15, 0x00, 0x26, 0xff, 0x00,
    0x75, 0x08, 0x96, 0x00, 0x01, 0xb1, 0x02,
    0xc0,

    0x05, 0x0d,       /* Configuration collection */
    0x09, 0x0e, 0xa1, 0x01,
    0x85, APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID,
    0x09, 0x22, 0xa1, 0x02,
    0x09, 0x52, 0x15, 0x00, 0x25, 0x0a,
    0x75, 0x08, 0x95, 0x01, 0xb1, 0x02,
    0xc0,
    0x09, 0x22, 0xa1, 0x00,
    0x85, APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID,
    0x09, 0x57, 0x09, 0x58,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0xb1, 0x02,
    0x75, 0x06, 0x95, 0x01, 0xb1, 0x03,
    0xc0, 0xc0
};

const size_t AppleTrackpadPrecisionDescriptorLength =
    sizeof(AppleTrackpadPrecisionDescriptor);

/* Microsoft's published default PTPHQA blob for uncertified prototypes. */
static const uint8_t AppleTrackpadPrecisionDefaultCertification[256] = {
    0xfc, 0x28, 0xfe, 0x84, 0x40, 0xcb, 0x9a, 0x87,
    0x0d, 0xbe, 0x57, 0x3c, 0xb6, 0x70, 0x09, 0x88,
    0x07, 0x97, 0x2d, 0x2b, 0xe3, 0x38, 0x34, 0xb6,
    0x6c, 0xed, 0xb0, 0xf7, 0xe5, 0x9c, 0xf6, 0xc2,
    0x2e, 0x84, 0x1b, 0xe8, 0xb4, 0x51, 0x78, 0x43,
    0x1f, 0x28, 0x4b, 0x7c, 0x2d, 0x53, 0xaf, 0xfc,
    0x47, 0x70, 0x1b, 0x59, 0x6f, 0x74, 0x43, 0xc4,
    0xf3, 0x47, 0x18, 0x53, 0x1a, 0xa2, 0xa1, 0x71,
    0xc7, 0x95, 0x0e, 0x31, 0x55, 0x21, 0xd3, 0xb5,
    0x1e, 0xe9, 0x0c, 0xba, 0xec, 0xb8, 0x89, 0x19,
    0x3e, 0xb3, 0xaf, 0x75, 0x81, 0x9d, 0x53, 0xb9,
    0x41, 0x57, 0xf4, 0x6d, 0x39, 0x25, 0x29, 0x7c,
    0x87, 0xd9, 0xb4, 0x98, 0x45, 0x7d, 0xa7, 0x26,
    0x9c, 0x65, 0x3b, 0x85, 0x68, 0x89, 0xd7, 0x3b,
    0xbd, 0xff, 0x14, 0x67, 0xf2, 0x2b, 0xf0, 0x2a,
    0x41, 0x54, 0xf0, 0xfd, 0x2c, 0x66, 0x7c, 0xf8,
    0xc0, 0x8f, 0x33, 0x13, 0x03, 0xf1, 0xd3, 0xc1,
    0x0b, 0x89, 0xd9, 0x1b, 0x62, 0xcd, 0x51, 0xb7,
    0x80, 0xb8, 0xaf, 0x3a, 0x10, 0xc1, 0x8a, 0x5b,
    0xe8, 0x8a, 0x56, 0xf0, 0x8c, 0xaa, 0xfa, 0x35,
    0xe9, 0x42, 0xc4, 0xd8, 0x55, 0xc3, 0x38, 0xcc,
    0x2b, 0x53, 0x5c, 0x69, 0x52, 0xd5, 0xc8, 0x73,
    0x02, 0x38, 0x7c, 0x73, 0xb6, 0x41, 0xe7, 0xff,
    0x05, 0xd8, 0x2b, 0x79, 0x9a, 0xe2, 0x34, 0x60,
    0x8f, 0xa3, 0x32, 0x1f, 0x09, 0x78, 0x62, 0xbc,
    0x80, 0xe3, 0x0f, 0xbd, 0x65, 0x20, 0x08, 0x13,
    0xc1, 0xe2, 0xee, 0x53, 0x2d, 0x86, 0x7e, 0xa7,
    0x5a, 0xc5, 0xd3, 0x7d, 0x98, 0xbe, 0x31, 0x48,
    0x1f, 0xfb, 0xda, 0xaf, 0xa2, 0xa8, 0x6a, 0x89,
    0xd6, 0xbf, 0xf2, 0xd3, 0x32, 0x2a, 0x9a, 0xe4,
    0xcf, 0x17, 0xb7, 0xb8, 0xf4, 0xe1, 0x33, 0x08,
    0x24, 0x8b, 0xc4, 0x43, 0xa5, 0xe5, 0x24, 0xc2
};

typedef struct _APPLE_TRACKPAD_POINT {
    int16_t X;
    int16_t Y;
} APPLE_TRACKPAD_POINT;

static int16_t
AppleTrackpadReadSigned16(const uint8_t *Data)
{
    uint16_t value = (uint16_t)((uint16_t)Data[0] |
                                ((uint16_t)Data[1] << 8));

    return (int16_t)value;
}

static uint32_t
AppleTrackpadRead32(const uint8_t *Data)
{
    return (uint32_t)Data[0] | ((uint32_t)Data[1] << 8) |
        ((uint32_t)Data[2] << 16) | ((uint32_t)Data[3] << 24);
}

static uint16_t
AppleTrackpadScaleCoordinate(int16_t Value, int Minimum, int Maximum,
                             int Invert)
{
    int32_t value = Value;
    int32_t scaled;

    if (value < Minimum)
        value = Minimum;
    if (value > Maximum)
        value = Maximum;
    if (Invert)
        value = Maximum - value;
    else
        value -= Minimum;
    scaled = value * (int32_t)APPLE_TRACKPAD_LOGICAL_MAX /
        (Maximum - Minimum);
    return (uint16_t)scaled;
}

static void
AppleTrackpadWrite16(uint8_t *Data, uint16_t Value)
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
}

static void
AppleTrackpadWrite32(uint8_t *Data, uint32_t Value)
{
    Data[0] = (uint8_t)Value;
    Data[1] = (uint8_t)(Value >> 8);
    Data[2] = (uint8_t)(Value >> 16);
    Data[3] = (uint8_t)(Value >> 24);
}

/*
 * J414s finger records do not contain a stable contact identifier.  Match the
 * current points to active Windows slots using a bounded rectangular
 * minimum-cost assignment.  A per-slot greedy match can swap two contacts
 * even when a lower-total-motion assignment exists, which breaks gesture
 * continuity.  The largest matrix here is only 5 by 16.
 */
static void
AppleTrackpadAssignExistingSlots(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const APPLE_TRACKPAD_POINT *Points,
    size_t PointCount,
    uint8_t PointUsed[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS],
    uint8_t SlotAssigned[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS]
    )
{
    size_t activeSlots[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS];
    size_t activeCount = 0;
    size_t rows;
    size_t columns;
    int rowsAreSlots;
    int64_t rowPotential[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS + 1U] = { 0 };
    int64_t columnPotential[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
    size_t matchedRow[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
    size_t previousColumn[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
    size_t slot;
    size_t row;

    for (slot = 0; slot < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; slot++) {
        if (State->Slots[slot].Active)
            activeSlots[activeCount++] = slot;
    }
    if (activeCount == 0U || PointCount == 0U)
        return;

    rowsAreSlots = activeCount <= PointCount;
    rows = rowsAreSlots ? activeCount : PointCount;
    columns = rowsAreSlots ? PointCount : activeCount;

    /* Rectangular Kuhn-Munkres assignment, with rows <= columns. */
    for (row = 1U; row <= rows; row++) {
        int64_t minimum[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U];
        uint8_t used[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS + 1U] = { 0 };
        size_t column = 0U;
        size_t nextColumn;

        for (nextColumn = 1U; nextColumn <= columns; nextColumn++)
            minimum[nextColumn] = INT64_MAX;
        matchedRow[0] = row;
        do {
            size_t currentRow = matchedRow[column];
            int64_t delta = INT64_MAX;

            used[column] = 1U;
            nextColumn = 0U;
            for (slot = 1U; slot <= columns; slot++) {
                size_t activeIndex;
                size_t pointIndex;
                int64_t dx;
                int64_t dy;
                int64_t reducedCost;

                if (used[slot])
                    continue;
                if (rowsAreSlots) {
                    activeIndex = activeSlots[currentRow - 1U];
                    pointIndex = slot - 1U;
                } else {
                    activeIndex = activeSlots[slot - 1U];
                    pointIndex = currentRow - 1U;
                }
                dx = (int64_t)State->Slots[activeIndex].RawX -
                    Points[pointIndex].X;
                dy = (int64_t)State->Slots[activeIndex].RawY -
                    Points[pointIndex].Y;
                reducedCost = dx * dx + dy * dy -
                    rowPotential[currentRow] - columnPotential[slot];
                if (reducedCost < minimum[slot]) {
                    minimum[slot] = reducedCost;
                    previousColumn[slot] = column;
                }
                if (minimum[slot] < delta) {
                    delta = minimum[slot];
                    nextColumn = slot;
                }
            }
            for (slot = 0U; slot <= columns; slot++) {
                if (used[slot]) {
                    rowPotential[matchedRow[slot]] += delta;
                    columnPotential[slot] -= delta;
                } else if (slot != 0U) {
                    minimum[slot] -= delta;
                }
            }
            column = nextColumn;
        } while (matchedRow[column] != 0U);

        do {
            nextColumn = previousColumn[column];
            matchedRow[column] = matchedRow[nextColumn];
            column = nextColumn;
        } while (column != 0U);
    }

    for (slot = 1U; slot <= columns; slot++) {
        size_t activeIndex;
        size_t pointIndex;

        if (matchedRow[slot] == 0U)
            continue;
        if (rowsAreSlots) {
            activeIndex = activeSlots[matchedRow[slot] - 1U];
            pointIndex = slot - 1U;
        } else {
            activeIndex = activeSlots[slot - 1U];
            pointIndex = matchedRow[slot] - 1U;
        }
        PointUsed[pointIndex] = 1U;
        SlotAssigned[activeIndex] = 1U;
        State->Slots[activeIndex].RawX = Points[pointIndex].X;
        State->Slots[activeIndex].RawY = Points[pointIndex].Y;
    }
}

void
AppleTrackpadPrecisionReset(APPLE_TRACKPAD_PRECISION_STATE *State)
{
    if (State != NULL) {
        memset(State, 0, sizeof(*State));
        State->SurfaceEnabled = 1;
        State->ButtonEnabled = 1;
        State->WidthHundredthsMm =
            APPLE_TRACKPAD_FALLBACK_WIDTH_HUNDREDTHS_MM;
        State->HeightHundredthsMm =
            APPLE_TRACKPAD_FALLBACK_HEIGHT_HUNDREDTHS_MM;
        State->RawMinX = APPLE_TRACKPAD_FALLBACK_RAW_MIN_X;
        State->RawMinY = APPLE_TRACKPAD_FALLBACK_RAW_MIN_Y;
        State->RawMaxX = APPLE_TRACKPAD_FALLBACK_RAW_MAX_X;
        State->RawMaxY = APPLE_TRACKPAD_FALLBACK_RAW_MAX_Y;
    }
}

void
AppleTrackpadPrecisionConfigureTap(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    int Enabled,
    uint16_t MaxTime100us,
    uint16_t MaxDistanceRaw,
    int ButtonDisabled
    )
{
    if (State == NULL)
        return;
    State->TapToClickEnabled = Enabled != 0;
    State->ButtonDisabled = ButtonDisabled != 0;
    State->TapMaxTime100us = MaxTime100us;
    State->TapMaxDistanceRaw = MaxDistanceRaw;
    State->TapCandidate = 0U;
    State->TapPreviousContactCount = 0U;
    State->TapReleasePending = 0U;
}

int
AppleTrackpadPrecisionTakeTapRelease(
    APPLE_TRACKPAD_PRECISION_STATE *State
    )
{
    int pending;

    if (State == NULL)
        return 0;
    pending = State->TapReleasePending != 0U;
    State->TapReleasePending = 0U;
    return pending;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionSetDimensions(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *DimensionsReport,
    size_t DimensionsReportLength
    )
{
    uint32_t width;
    uint32_t height;
    int16_t minX;
    int16_t minY;
    int16_t maxX;
    int16_t maxY;

    if (State == NULL || DimensionsReport == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (DimensionsReportLength < 17U ||
        DimensionsReport[0] != APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID)
        return AppleTrackpadPrecisionInvalidReport;
    width = AppleTrackpadRead32(DimensionsReport + 1);
    height = AppleTrackpadRead32(DimensionsReport + 5);
    minX = AppleTrackpadReadSigned16(DimensionsReport + 9);
    minY = AppleTrackpadReadSigned16(DimensionsReport + 11);
    maxX = AppleTrackpadReadSigned16(DimensionsReport + 13);
    maxY = AppleTrackpadReadSigned16(DimensionsReport + 15);
    if (width == 0 || height == 0 || minX >= maxX || minY >= maxY ||
        width > (UINT16_MAX * 254U - 127U) / 10U ||
        height > (UINT16_MAX * 254U - 127U) / 10U)
        return AppleTrackpadPrecisionInvalidReport;
    State->WidthHundredthsMm = width;
    State->HeightHundredthsMm = height;
    State->RawMinX = minX;
    State->RawMinY = minY;
    State->RawMaxX = maxX;
    State->RawMaxY = maxY;
    return AppleTrackpadPrecisionSuccess;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionBuildDescriptor(
    const APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t *Descriptor,
    size_t DescriptorCapacity,
    size_t *DescriptorLength
    )
{
    uint32_t physicalX;
    uint32_t physicalY;
    size_t index;

    if (State == NULL || Descriptor == NULL || DescriptorLength == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (DescriptorCapacity < AppleTrackpadPrecisionDescriptorLength)
        return AppleTrackpadPrecisionBufferTooSmall;
    if (State->WidthHundredthsMm >
            (UINT16_MAX * 254U - 127U) / 10U ||
        State->HeightHundredthsMm >
            (UINT16_MAX * 254U - 127U) / 10U)
        return AppleTrackpadPrecisionInvalidReport;
    physicalX = (State->WidthHundredthsMm * 10U + 127U) / 254U;
    physicalY = (State->HeightHundredthsMm * 10U + 127U) / 254U;
    if (physicalX == 0 || physicalX > UINT16_MAX ||
        physicalY == 0 || physicalY > UINT16_MAX)
        return AppleTrackpadPrecisionInvalidReport;

    memcpy(Descriptor, AppleTrackpadPrecisionDescriptor,
           AppleTrackpadPrecisionDescriptorLength);
    for (index = 0; index + 6U < AppleTrackpadPrecisionDescriptorLength;
         index++) {
        if (Descriptor[index] == 0x09 && Descriptor[index + 1] == 0x30 &&
            Descriptor[index + 2] == 0x35 && Descriptor[index + 3] == 0x00 &&
            Descriptor[index + 4] == 0x46) {
            Descriptor[index + 5] = (uint8_t)physicalX;
            Descriptor[index + 6] = (uint8_t)(physicalX >> 8);
        } else if (Descriptor[index] == 0x09 &&
                   Descriptor[index + 1] == 0x31 &&
                   Descriptor[index + 2] == 0x46) {
            Descriptor[index + 3] = (uint8_t)physicalY;
            Descriptor[index + 4] = (uint8_t)(physicalY >> 8);
        }
    }
    *DescriptorLength = AppleTrackpadPrecisionDescriptorLength;
    return AppleTrackpadPrecisionSuccess;
}

/*
 * Pad-space counts per unit of pointer motion.
 *
 * Contacts are reported over the full 0..32767 logical range regardless of the
 * pad's physical size, so this is a pure sensitivity choice: a shift of 4 puts
 * roughly two thousand counts of pointer travel across one edge-to-edge swipe,
 * which lands a cursor about a screen-width away.
 */
#define APPLE_TRACKPAD_PRECISION_MOUSE_SCALE_SHIFT 4

int
AppleTrackpadPrecisionMouseModeActive(
    const APPLE_TRACKPAD_PRECISION_STATE *State
    )
{
    if (State == NULL)
        return 0;
    return State->InputMode != APPLE_TRACKPAD_PRECISION_INPUT_MODE_MULTITOUCH;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionBuildMouseReport(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH],
    uint8_t MouseReport[APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_LENGTH]
    )
{
    const int32_t divisor = 1 << APPLE_TRACKPAD_PRECISION_MOUSE_SCALE_SHIFT;
    size_t index;
    int found = 0;
    uint16_t x = 0;
    uint16_t y = 0;
    int32_t stepX = 0;
    int32_t stepY = 0;

    if (State == NULL || PrecisionReport == NULL || MouseReport == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (PrecisionReport[0] != APPLE_TRACKPAD_PRECISION_REPORT_ID)
        return AppleTrackpadPrecisionInvalidReport;

    /*
     * The primary contact is the first one still touching.  Tracking the
     * lowest active slot rather than a remembered identifier keeps a lifted
     * finger from dragging the cursor: when it goes, the next frame simply has
     * a different primary and the discontinuity is absorbed by restarting.
     */
    for (index = 0; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        const uint8_t *contact = PrecisionReport + 1 +
            index * APPLE_TRACKPAD_PRECISION_CONTACT_LENGTH;

        if ((contact[0] & 0x02U) == 0U) /* Tip Switch */
            continue;
        x = (uint16_t)(contact[5] | ((uint16_t)contact[6] << 8));
        y = (uint16_t)(contact[7] | ((uint16_t)contact[8] << 8));
        found = 1;
        break;
    }

    if (!found) {
        State->MouseTracking = 0U;
        State->MouseRemainderX = 0;
        State->MouseRemainderY = 0;
    } else if (!State->MouseTracking) {
        /* First frame of a touch establishes the origin and moves nothing. */
        State->MouseTracking = 1U;
        State->MouseRemainderX = 0;
        State->MouseRemainderY = 0;
    } else {
        int32_t accX = (int32_t)State->MouseRemainderX +
            ((int32_t)x - (int32_t)State->MouseLastX);
        int32_t accY = (int32_t)State->MouseRemainderY +
            ((int32_t)y - (int32_t)State->MouseLastY);

        stepX = accX / divisor;
        stepY = accY / divisor;
        State->MouseRemainderX = (int16_t)(accX - stepX * divisor);
        State->MouseRemainderY = (int16_t)(accY - stepY * divisor);
        if (stepX > 127)
            stepX = 127;
        else if (stepX < -127)
            stepX = -127;
        if (stepY > 127)
            stepY = 127;
        else if (stepY < -127)
            stepY = -127;
    }

    if (found) {
        State->MouseLastX = x;
        State->MouseLastY = y;
    }

    MouseReport[0] = APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID;
    MouseReport[1] = (uint8_t)(PrecisionReport[49] & 0x01U);
    MouseReport[2] = (uint8_t)(int8_t)stepX;
    MouseReport[3] = (uint8_t)(int8_t)stepY;
    return AppleTrackpadPrecisionSuccess;
}

static APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslateLayout(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH],
    uint8_t ExpectedReportId,
    size_t HeaderLength,
    size_t FingerCountOffset,
    size_t ButtonsOffset,
    size_t FirstFingerOffset
    )
{
    APPLE_TRACKPAD_POINT points[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS];
    uint8_t pointUsed[APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS] = { 0 };
    uint8_t slotAssigned[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS] = { 0 };
    uint8_t pointCount = 0;
    uint8_t reportedCount = 0;
    uint8_t tapTriggered = 0;
    uint8_t hardwareCount;
    size_t availableRecords;
    size_t index;

    if (State == NULL || AppleReport == NULL || PrecisionReport == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (AppleReportLength < HeaderLength ||
        (ExpectedReportId != 0U && AppleReport[0] != ExpectedReportId) ||
        FingerCountOffset >= HeaderLength || ButtonsOffset >= HeaderLength ||
        FirstFingerOffset != HeaderLength ||
        (AppleReportLength - HeaderLength) %
            APPLE_TRACKPAD_FINGER_LENGTH != 0)
        return AppleTrackpadPrecisionInvalidReport;

    availableRecords = (AppleReportLength - HeaderLength) /
        APPLE_TRACKPAD_FINGER_LENGTH;
    hardwareCount = AppleReport[FingerCountOffset];
    if (hardwareCount > availableRecords ||
        hardwareCount > APPLE_TRACKPAD_MAX_HARDWARE_CONTACTS)
        return AppleTrackpadPrecisionInvalidReport;

    for (index = 0; index < hardwareCount; index++) {
        const uint8_t *finger = AppleReport + FirstFingerOffset +
            index * APPLE_TRACKPAD_FINGER_LENGTH;

        if (AppleTrackpadReadSigned16(
                finger + APPLE_TRACKPAD_FINGER_TOUCH_MAJOR_OFFSET) == 0)
            continue;
        points[pointCount].X = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_X_OFFSET);
        points[pointCount].Y = AppleTrackpadReadSigned16(
            finger + APPLE_TRACKPAD_FINGER_Y_OFFSET);
        pointCount++;
    }
    if (!State->SurfaceEnabled)
        pointCount = 0;

    if (!State->TapToClickEnabled || State->ButtonDisabled ||
        (AppleReport[ButtonsOffset] & 1U) != 0U) {
        State->TapCandidate = 0U;
    } else if (pointCount == 1U) {
        if (State->TapPreviousContactCount == 0U) {
            State->TapCandidate = 1U;
            State->TapStartScanTime100us = ScanTime100us;
            State->TapStartRawX = points[0].X;
            State->TapStartRawY = points[0].Y;
        } else if (State->TapCandidate) {
            int64_t dx = (int64_t)points[0].X - State->TapStartRawX;
            int64_t dy = (int64_t)points[0].Y - State->TapStartRawY;
            uint64_t distanceSquared =
                (uint64_t)(dx * dx) + (uint64_t)(dy * dy);
            uint64_t maximumSquared =
                (uint64_t)State->TapMaxDistanceRaw *
                (uint64_t)State->TapMaxDistanceRaw;
            uint16_t elapsed =
                (uint16_t)(ScanTime100us - State->TapStartScanTime100us);

            if (elapsed > State->TapMaxTime100us ||
                distanceSquared > maximumSquared)
                State->TapCandidate = 0U;
        }
    } else if (pointCount == 0U) {
        uint16_t elapsed =
            (uint16_t)(ScanTime100us - State->TapStartScanTime100us);

        if (State->TapCandidate && State->TapPreviousContactCount == 1U &&
            elapsed <= State->TapMaxTime100us)
            tapTriggered = 1U;
        State->TapCandidate = 0U;
    } else {
        State->TapCandidate = 0U;
    }
    State->TapPreviousContactCount = pointCount;

    AppleTrackpadAssignExistingSlots(
        State, points, pointCount, pointUsed, slotAssigned);

    for (index = 0; index < pointCount; index++) {
        size_t slot;

        if (pointUsed[index])
            continue;
        for (slot = 0; slot < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; slot++) {
            if (!State->Slots[slot].Active) {
                State->Slots[slot].Active = 1;
                State->Slots[slot].RawX = points[index].X;
                State->Slots[slot].RawY = points[index].Y;
                pointUsed[index] = 1;
                slotAssigned[slot] = 1;
                break;
            }
        }
    }

    memset(PrecisionReport, 0, APPLE_TRACKPAD_PRECISION_REPORT_LENGTH);
    PrecisionReport[0] = APPLE_TRACKPAD_PRECISION_REPORT_ID;
    for (index = 0; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        APPLE_TRACKPAD_PRECISION_SLOT *slot = &State->Slots[index];
        uint8_t *contact = PrecisionReport + 1 +
            index * APPLE_TRACKPAD_PRECISION_CONTACT_LENGTH;

        if (!slot->Active)
            continue;
        if (slotAssigned[index] && State->SurfaceEnabled)
            contact[0] |= 0x03U; /* Confidence and Tip Switch */
        AppleTrackpadWrite32(contact + 1, (uint32_t)index);
        AppleTrackpadWrite16(contact + 5,
            AppleTrackpadScaleCoordinate(slot->RawX,
                State->RawMinX, State->RawMaxX, 0));
        AppleTrackpadWrite16(contact + 7,
            AppleTrackpadScaleCoordinate(slot->RawY,
                State->RawMinY, State->RawMaxY, 1));
        reportedCount++;
    }
    AppleTrackpadWrite16(PrecisionReport + 46, ScanTime100us);
    PrecisionReport[48] = reportedCount;
    if (State->ButtonEnabled && !State->ButtonDisabled)
        PrecisionReport[49] =
            AppleReport[ButtonsOffset] & 1U;
    if (tapTriggered && State->ButtonEnabled && !State->ButtonDisabled) {
        PrecisionReport[49] = 1U;
        State->TapReleasePending = 1U;
    }

    for (index = 0; index < APPLE_TRACKPAD_PRECISION_MAX_CONTACTS; index++) {
        if (State->Slots[index].Active && !slotAssigned[index])
            State->Slots[index].Active = 0;
    }
    return AppleTrackpadPrecisionSuccess;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslate(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH]
    )
{
    return AppleTrackpadPrecisionTranslateLayout(
        State, AppleReport, AppleReportLength, ScanTime100us,
        PrecisionReport, APPLE_TRACKPAD_SPI_REPORT_ID,
        APPLE_TRACKPAD_SPI_HEADER_LENGTH,
        APPLE_TRACKPAD_SPI_FINGER_COUNT_OFFSET,
        APPLE_TRACKPAD_SPI_BUTTONS_OFFSET,
        APPLE_TRACKPAD_SPI_FIRST_FINGER_OFFSET);
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslateMtp(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH]
    )
{
    const uint8_t *frame = AppleReport;
    size_t frameLength = AppleReportLength;

    if (AppleReport != NULL &&
        AppleReportLength >= 1U + APPLE_TRACKPAD_MTP_HEADER_LENGTH &&
        AppleReport[0] == APPLE_TRACKPAD_MTP_REPORT_ID &&
        (AppleReportLength - 1U - APPLE_TRACKPAD_MTP_HEADER_LENGTH) %
            APPLE_TRACKPAD_FINGER_LENGTH == 0U) {
        frame++;
        frameLength--;
    }
    return AppleTrackpadPrecisionTranslateLayout(
        State, frame, frameLength, ScanTime100us, PrecisionReport, 0U,
        APPLE_TRACKPAD_MTP_HEADER_LENGTH,
        APPLE_TRACKPAD_MTP_FINGER_COUNT_OFFSET,
        APPLE_TRACKPAD_MTP_BUTTONS_OFFSET,
        APPLE_TRACKPAD_MTP_FIRST_FINGER_OFFSET);
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionGetFeature(
    const APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t ReportId,
    uint8_t *Report,
    size_t ReportCapacity,
    size_t *ReportLength
    )
{
    size_t required;

    if (State == NULL || Report == NULL || ReportLength == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (ReportId == APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID)
        required = 257U;
    else if (ReportId == APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID)
        required = 3U;
    else
        required = 2U;
    if (ReportCapacity < required)
        return AppleTrackpadPrecisionBufferTooSmall;
    memset(Report, 0, required);
    Report[0] = ReportId;
    if (ReportId == APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID) {
        Report[1] = APPLE_TRACKPAD_PRECISION_MAX_CONTACTS;
        Report[2] = 0U; /* depressible/click-pad; feedback is device initiated */
    }
    else if (ReportId == APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID)
        Report[1] = State->InputMode;
    else if (ReportId == APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID)
        Report[1] = (uint8_t)(State->SurfaceEnabled |
                              (State->ButtonEnabled << 1));
    else if (ReportId == APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID)
        memcpy(Report + 1, AppleTrackpadPrecisionDefaultCertification,
               sizeof(AppleTrackpadPrecisionDefaultCertification));
    else
        return AppleTrackpadPrecisionUnsupportedReport;
    *ReportLength = required;
    return AppleTrackpadPrecisionSuccess;
}

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionSetFeature(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t ReportId,
    const uint8_t *Report,
    size_t ReportLength
    )
{
    if (State == NULL || Report == NULL)
        return AppleTrackpadPrecisionInvalidArgument;
    if (ReportLength < 2 || Report[0] != ReportId)
        return AppleTrackpadPrecisionInvalidReport;
    if (ReportId == APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID) {
        uint8_t inputMode = Report[1] == 3U ? 3U : 0U;

        if (inputMode != State->InputMode)
            memset(State->Slots, 0, sizeof(State->Slots));
        State->InputMode = inputMode;
    } else if (ReportId == APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID) {
        State->SurfaceEnabled = Report[1] & 1U;
        State->ButtonEnabled = (Report[1] >> 1) & 1U;
    } else {
        return AppleTrackpadPrecisionUnsupportedReport;
    }
    return AppleTrackpadPrecisionSuccess;
}
