/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define APPLE_TRACKPAD_PRECISION_MAX_CONTACTS 5U
#define APPLE_TRACKPAD_PRECISION_REPORT_ID 1U
#define APPLE_TRACKPAD_PRECISION_CAPS_REPORT_ID 2U
#define APPLE_TRACKPAD_PRECISION_CERT_REPORT_ID 3U
#define APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID 4U
#define APPLE_TRACKPAD_PRECISION_SELECT_REPORT_ID 5U
#define APPLE_TRACKPAD_PRECISION_CONTACT_LENGTH 9U
#define APPLE_TRACKPAD_PRECISION_REPORT_LENGTH 50U
#define APPLE_TRACKPAD_PRECISION_DESCRIPTOR_MAX_LENGTH 640U
#define APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID 0xd9U

typedef struct _APPLE_TRACKPAD_PRECISION_SLOT {
    int Active;
    int16_t RawX;
    int16_t RawY;
} APPLE_TRACKPAD_PRECISION_SLOT;

typedef struct _APPLE_TRACKPAD_PRECISION_STATE {
    APPLE_TRACKPAD_PRECISION_SLOT Slots[APPLE_TRACKPAD_PRECISION_MAX_CONTACTS];
    uint8_t InputMode;
    uint8_t SurfaceEnabled;
    uint8_t ButtonEnabled;
    uint32_t WidthHundredthsMm;
    uint32_t HeightHundredthsMm;
    int16_t RawMinX;
    int16_t RawMinY;
    int16_t RawMaxX;
    int16_t RawMaxY;
    uint8_t TapToClickEnabled;
    uint8_t ButtonDisabled;
    uint8_t TapCandidate;
    uint8_t TapPreviousContactCount;
    uint8_t TapReleasePending;
    uint16_t TapStartScanTime100us;
    uint16_t TapMaxTime100us;
    uint16_t TapMaxDistanceRaw;
    int16_t TapStartRawX;
    int16_t TapStartRawY;
} APPLE_TRACKPAD_PRECISION_STATE;

typedef enum _APPLE_TRACKPAD_PRECISION_STATUS {
    AppleTrackpadPrecisionSuccess = 0,
    AppleTrackpadPrecisionInvalidArgument,
    AppleTrackpadPrecisionInvalidReport,
    AppleTrackpadPrecisionBufferTooSmall,
    AppleTrackpadPrecisionUnsupportedReport
} APPLE_TRACKPAD_PRECISION_STATUS;

extern const uint8_t AppleTrackpadPrecisionDescriptor[];
extern const size_t AppleTrackpadPrecisionDescriptorLength;

void
AppleTrackpadPrecisionReset(
    APPLE_TRACKPAD_PRECISION_STATE *State
    );

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionSetDimensions(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *DimensionsReport,
    size_t DimensionsReportLength
    );

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionBuildDescriptor(
    const APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t *Descriptor,
    size_t DescriptorCapacity,
    size_t *DescriptorLength
    );

void
AppleTrackpadPrecisionConfigureTap(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    int Enabled,
    uint16_t MaxTime100us,
    uint16_t MaxDistanceRaw,
    int ButtonDisabled
    );

/*
 * A synthesized tap is emitted as a button-down contact-up report.  The
 * transport must immediately submit the same report with Button 1 clear
 * when this function returns non-zero, so a stopped input stream cannot
 * leave the logical button held.
 */
int
AppleTrackpadPrecisionTakeTapRelease(
    APPLE_TRACKPAD_PRECISION_STATE *State
    );

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslate(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH]
    );

/*
 * Translate the built-in DockChannel/MTP frame.  Unlike the SPI transport,
 * MTP carries the 38-byte vendor header directly and may prefix it with the
 * synthetic Linux/Apple report ID 0x75.
 */
APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionTranslateMtp(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint16_t ScanTime100us,
    uint8_t PrecisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH]
    );

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionGetFeature(
    const APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t ReportId,
    uint8_t *Report,
    size_t ReportCapacity,
    size_t *ReportLength
    );

APPLE_TRACKPAD_PRECISION_STATUS
AppleTrackpadPrecisionSetFeature(
    APPLE_TRACKPAD_PRECISION_STATE *State,
    uint8_t ReportId,
    const uint8_t *Report,
    size_t ReportLength
    );
