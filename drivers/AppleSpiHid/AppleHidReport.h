/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum _APPLE_HID_REPORT_STATUS {
    AppleHidReportSuccess = 0,
    AppleHidReportInvalidArgument,
    AppleHidReportInvalidDescriptor,
    AppleHidReportEmptyReport,
    AppleHidReportInvalidReport
} APPLE_HID_REPORT_STATUS;

typedef struct _APPLE_HID_INPUT_LAYOUT {
    uint32_t ReportBits[256];
    uint8_t ReportSeen[256];
    int UsesReportIds;
} APPLE_HID_INPUT_LAYOUT;

APPLE_HID_REPORT_STATUS
AppleHidDescriptorUsesReportIds(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    int *UsesReportIds
    );

APPLE_HID_REPORT_STATUS
AppleHidGetReportId(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    const uint8_t *Report,
    size_t ReportLength,
    uint8_t *ReportId
    );

APPLE_HID_REPORT_STATUS
AppleHidBuildInputLayout(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    APPLE_HID_INPUT_LAYOUT *Layout
    );

APPLE_HID_REPORT_STATUS
AppleHidValidateInputReportWithLayout(
    const APPLE_HID_INPUT_LAYOUT *Layout,
    const uint8_t *Report,
    size_t ReportLength,
    uint8_t *ReportId,
    size_t *ExpectedLength
    );

APPLE_HID_REPORT_STATUS
AppleHidValidateInputReport(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    const uint8_t *Report,
    size_t ReportLength,
    uint8_t *ReportId,
    size_t *ExpectedLength
    );
