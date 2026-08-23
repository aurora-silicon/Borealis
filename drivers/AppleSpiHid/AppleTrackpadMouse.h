/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

#define APPLE_TRACKPAD_MOUSE_REPORT_ID 6U
#define APPLE_TRACKPAD_MOUSE_REPORT_LENGTH 4U

typedef struct _APPLE_TRACKPAD_MOUSE_STATE {
    int Active;
    int16_t LastX;
    int16_t LastY;
    int32_t RemainderX;
    int32_t RemainderY;
} APPLE_TRACKPAD_MOUSE_STATE;

typedef enum _APPLE_TRACKPAD_MOUSE_STATUS {
    AppleTrackpadMouseSuccess = 0,
    AppleTrackpadMouseInvalidArgument,
    AppleTrackpadMouseInvalidReport
} APPLE_TRACKPAD_MOUSE_STATUS;

extern const uint8_t AppleTrackpadMouseDescriptor[];
extern const size_t AppleTrackpadMouseDescriptorLength;

void
AppleTrackpadMouseReset(
    APPLE_TRACKPAD_MOUSE_STATE *State
    );

APPLE_TRACKPAD_MOUSE_STATUS
AppleTrackpadMouseTranslate(
    APPLE_TRACKPAD_MOUSE_STATE *State,
    const uint8_t *AppleReport,
    size_t AppleReportLength,
    uint8_t MouseReport[APPLE_TRACKPAD_MOUSE_REPORT_LENGTH]
    );
