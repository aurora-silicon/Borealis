/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#include "AppleHidReport.h"

#include <limits.h>
#include <string.h>

#define HID_LONG_ITEM_PREFIX 0xfeU
#define HID_REPORT_ID_ITEM 0x85U
#define HID_ITEM_TYPE_MAIN 0U
#define HID_ITEM_TYPE_GLOBAL 1U
#define HID_MAIN_ITEM_INPUT 8U
#define HID_GLOBAL_ITEM_REPORT_SIZE 7U
#define HID_GLOBAL_ITEM_REPORT_ID 8U
#define HID_GLOBAL_ITEM_REPORT_COUNT 9U
#define HID_GLOBAL_ITEM_PUSH 10U
#define HID_GLOBAL_ITEM_POP 11U
#define HID_GLOBAL_STACK_MAX 8U

typedef struct _APPLE_HID_GLOBAL_STATE {
    uint32_t ReportSize;
    uint32_t ReportCount;
    uint8_t ReportId;
} APPLE_HID_GLOBAL_STATE;

static uint32_t
AppleHidReadItemValue(
    const uint8_t *Data,
    size_t DataLength
    )
{
    uint32_t value = 0;
    size_t index;

    for (index = 0; index < DataLength; index++)
        value |= (uint32_t)Data[index] << (index * 8U);
    return value;
}

APPLE_HID_REPORT_STATUS
AppleHidDescriptorUsesReportIds(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    int *UsesReportIds
    )
{
    size_t offset = 0;

    if (Descriptor == NULL || UsesReportIds == NULL)
        return AppleHidReportInvalidArgument;

    *UsesReportIds = 0;
    while (offset < DescriptorLength) {
        uint8_t prefix = Descriptor[offset++];
        size_t dataLength;

        if (prefix == HID_LONG_ITEM_PREFIX) {
            if (DescriptorLength - offset < 2)
                return AppleHidReportInvalidDescriptor;
            dataLength = Descriptor[offset];
            offset += 2;
        } else {
            uint8_t sizeCode = prefix & 3U;

            dataLength = sizeCode == 3 ? 4 : sizeCode;
            if (prefix == HID_REPORT_ID_ITEM) {
                if (DescriptorLength - offset < dataLength)
                    return AppleHidReportInvalidDescriptor;
                *UsesReportIds = 1;
                return AppleHidReportSuccess;
            }
        }

        if (dataLength > DescriptorLength - offset)
            return AppleHidReportInvalidDescriptor;
        offset += dataLength;
    }

    return AppleHidReportSuccess;
}

APPLE_HID_REPORT_STATUS
AppleHidGetReportId(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    const uint8_t *Report,
    size_t ReportLength,
    uint8_t *ReportId
    )
{
    APPLE_HID_REPORT_STATUS status;
    int usesReportIds;

    if (Report == NULL || ReportId == NULL)
        return AppleHidReportInvalidArgument;

    status = AppleHidDescriptorUsesReportIds(Descriptor, DescriptorLength,
                                             &usesReportIds);
    if (status != AppleHidReportSuccess)
        return status;
    if (usesReportIds && ReportLength == 0)
        return AppleHidReportEmptyReport;

    *ReportId = usesReportIds ? Report[0] : 0;
    return AppleHidReportSuccess;
}

APPLE_HID_REPORT_STATUS
AppleHidBuildInputLayout(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    APPLE_HID_INPUT_LAYOUT *Layout
    )
{
    APPLE_HID_GLOBAL_STATE state = { 0 };
    APPLE_HID_GLOBAL_STATE stack[HID_GLOBAL_STACK_MAX];
    size_t stackDepth = 0;
    size_t offset = 0;
    int sawInput = 0;

    if (Descriptor == NULL || Layout == NULL)
        return AppleHidReportInvalidArgument;
    memset(Layout, 0, sizeof(*Layout));

    while (offset < DescriptorLength) {
        uint8_t prefix = Descriptor[offset++];
        size_t dataLength;
        uint8_t type;
        uint8_t tag;
        uint32_t value;

        if (prefix == HID_LONG_ITEM_PREFIX) {
            if (DescriptorLength - offset < 2U)
                return AppleHidReportInvalidDescriptor;
            dataLength = Descriptor[offset];
            offset += 2U;
            if (dataLength > DescriptorLength - offset)
                return AppleHidReportInvalidDescriptor;
            offset += dataLength;
            continue;
        }

        dataLength = (prefix & 3U) == 3U ? 4U : (prefix & 3U);
        if (dataLength > DescriptorLength - offset)
            return AppleHidReportInvalidDescriptor;
        type = (prefix >> 2) & 3U;
        tag = prefix >> 4;
        value = AppleHidReadItemValue(Descriptor + offset, dataLength);
        offset += dataLength;

        if (type == HID_ITEM_TYPE_GLOBAL) {
            if (tag == HID_GLOBAL_ITEM_REPORT_SIZE) {
                state.ReportSize = value;
            } else if (tag == HID_GLOBAL_ITEM_REPORT_ID) {
                if (dataLength != 1U || value == 0U || value > UINT8_MAX)
                    return AppleHidReportInvalidDescriptor;
                state.ReportId = (uint8_t)value;
                Layout->UsesReportIds = 1;
            } else if (tag == HID_GLOBAL_ITEM_REPORT_COUNT) {
                state.ReportCount = value;
            } else if (tag == HID_GLOBAL_ITEM_PUSH) {
                if (dataLength != 0U || stackDepth == HID_GLOBAL_STACK_MAX)
                    return AppleHidReportInvalidDescriptor;
                stack[stackDepth++] = state;
            } else if (tag == HID_GLOBAL_ITEM_POP) {
                if (dataLength != 0U || stackDepth == 0U)
                    return AppleHidReportInvalidDescriptor;
                state = stack[--stackDepth];
            }
        } else if (type == HID_ITEM_TYPE_MAIN && tag == HID_MAIN_ITEM_INPUT) {
            uint32_t bits;

            if (state.ReportCount != 0U &&
                state.ReportSize > UINT32_MAX / state.ReportCount)
                return AppleHidReportInvalidDescriptor;
            bits = state.ReportSize * state.ReportCount;
            if (bits == 0U)
                return AppleHidReportInvalidDescriptor;
            if (Layout->ReportBits[state.ReportId] > UINT32_MAX - bits)
                return AppleHidReportInvalidDescriptor;
            Layout->ReportBits[state.ReportId] += bits;
            Layout->ReportSeen[state.ReportId] = 1U;
            sawInput = 1;
        }
    }

    if (!sawInput || (Layout->UsesReportIds && Layout->ReportSeen[0] != 0U))
        return AppleHidReportInvalidDescriptor;
    return AppleHidReportSuccess;
}

APPLE_HID_REPORT_STATUS
AppleHidValidateInputReportWithLayout(
    const APPLE_HID_INPUT_LAYOUT *Layout,
    const uint8_t *Report,
    size_t ReportLength,
    uint8_t *ReportId,
    size_t *ExpectedLength
    )
{
    if (Layout == NULL || Report == NULL || ReportId == NULL ||
        ExpectedLength == NULL)
        return AppleHidReportInvalidArgument;
    *ExpectedLength = 0U;
    if (Layout->UsesReportIds && ReportLength == 0U)
        return AppleHidReportEmptyReport;
    *ReportId = Layout->UsesReportIds ? Report[0] : 0U;
    if (Layout->ReportSeen[*ReportId] == 0U)
        return AppleHidReportInvalidReport;
    *ExpectedLength = (size_t)(Layout->ReportBits[*ReportId] / 8U) +
        (Layout->ReportBits[*ReportId] % 8U != 0U ? 1U : 0U) +
        (Layout->UsesReportIds ? 1U : 0U);
    if (ReportLength != *ExpectedLength)
        return AppleHidReportInvalidReport;
    return AppleHidReportSuccess;
}

APPLE_HID_REPORT_STATUS
AppleHidValidateInputReport(
    const uint8_t *Descriptor,
    size_t DescriptorLength,
    const uint8_t *Report,
    size_t ReportLength,
    uint8_t *ReportId,
    size_t *ExpectedLength
    )
{
    APPLE_HID_INPUT_LAYOUT layout;
    APPLE_HID_REPORT_STATUS status;

    status = AppleHidBuildInputLayout(Descriptor, DescriptorLength, &layout);
    if (status != AppleHidReportSuccess)
        return status;
    return AppleHidValidateInputReportWithLayout(
        &layout, Report, ReportLength, ReportId, ExpectedLength);
}
