/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only */

#include "../AppleHidReport.h"

#include <assert.h>
#include <stdio.h>

static void
TestReportIdDescriptor(void)
{
    static const uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x07, 0xc0
    };
    static const uint8_t report[] = { 7, 1, 2 };
    int usesReportIds;
    uint8_t reportId;

    assert(AppleHidDescriptorUsesReportIds(descriptor, sizeof(descriptor),
                                           &usesReportIds) ==
           AppleHidReportSuccess);
    assert(usesReportIds);
    assert(AppleHidGetReportId(descriptor, sizeof(descriptor), report,
                               sizeof(report), &reportId) ==
           AppleHidReportSuccess);
    assert(reportId == 7);
}

static void
TestNoReportId(void)
{
    static const uint8_t descriptor[] = {
        0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0xc0
    };
    static const uint8_t report[] = { 0xaa, 0xbb };
    int usesReportIds;
    uint8_t reportId;

    assert(AppleHidDescriptorUsesReportIds(descriptor, sizeof(descriptor),
                                           &usesReportIds) ==
           AppleHidReportSuccess);
    assert(!usesReportIds);
    assert(AppleHidGetReportId(descriptor, sizeof(descriptor), report,
                               sizeof(report), &reportId) ==
           AppleHidReportSuccess);
    assert(reportId == 0);
}

static void
TestLongAndMalformedItems(void)
{
    static const uint8_t descriptor[] = {
        0xfe, 0x02, 0x01, 0xaa, 0xbb, 0x85, 0x03
    };
    static const uint8_t truncatedLong[] = { 0xfe, 0x04, 0x01, 0xaa };
    static const uint8_t truncatedShort[] = { 0x75 };
    int usesReportIds;

    assert(AppleHidDescriptorUsesReportIds(descriptor, sizeof(descriptor),
                                           &usesReportIds) ==
           AppleHidReportSuccess);
    assert(usesReportIds);
    assert(AppleHidDescriptorUsesReportIds(truncatedLong,
                                           sizeof(truncatedLong),
                                           &usesReportIds) ==
           AppleHidReportInvalidDescriptor);
    assert(AppleHidDescriptorUsesReportIds(truncatedShort,
                                           sizeof(truncatedShort),
                                           &usesReportIds) ==
           AppleHidReportInvalidDescriptor);
}

static void
TestExactInputLengths(void)
{
    static const uint8_t descriptor[] = {
        0x85, 0x01,       /* Report ID 1 */
        0x75, 0x01,       /* Report Size 1 */
        0x95, 0x08,       /* Report Count 8 */
        0x81, 0x02,       /* Input: 1 byte */
        0xa4,             /* Push */
        0x85, 0x02,       /* Report ID 2 */
        0x75, 0x08,
        0x95, 0x03,
        0x81, 0x02,       /* Input: 3 bytes */
        0xb4              /* Pop */
    };
    static const uint8_t report1[] = { 1, 0x55 };
    static const uint8_t report2[] = { 2, 1, 2, 3 };
    static const uint8_t unknownReport[] = { 3 };
    uint8_t reportId = 0;
    size_t expectedLength = 0;

    assert(AppleHidValidateInputReport(
               descriptor, sizeof(descriptor), report1, sizeof(report1),
               &reportId, &expectedLength) == AppleHidReportSuccess);
    assert(reportId == 1 && expectedLength == 2);
    assert(AppleHidValidateInputReport(
               descriptor, sizeof(descriptor), report2, sizeof(report2),
               &reportId, &expectedLength) == AppleHidReportSuccess);
    assert(reportId == 2 && expectedLength == 4);
    assert(AppleHidValidateInputReport(
               descriptor, sizeof(descriptor), report2, 3,
               &reportId, &expectedLength) == AppleHidReportInvalidReport);
    assert(AppleHidValidateInputReport(
               descriptor, sizeof(descriptor), unknownReport,
               sizeof(unknownReport), &reportId, &expectedLength) ==
           AppleHidReportInvalidReport);
}

static void
TestInputWithoutReportId(void)
{
    static const uint8_t descriptor[] = {
        0x75, 0x01,
        0x95, 0x0a,
        0x81, 0x02
    };
    static const uint8_t report[] = { 0x01, 0x02 };
    uint8_t reportId = 99;
    size_t expectedLength = 0;

    assert(AppleHidValidateInputReport(
               descriptor, sizeof(descriptor), report, sizeof(report),
               &reportId, &expectedLength) == AppleHidReportSuccess);
    assert(reportId == 0 && expectedLength == 2);
}

static void
TestBootKeyboardInputAndLedOutput(void)
{
    static const uint8_t descriptor[] = {
        0x05, 0x01,       /* Usage Page (Generic Desktop) */
        0x09, 0x06,       /* Usage (Keyboard) */
        0xa1, 0x01,       /* Collection (Application) */
        0x05, 0x07,       /* Usage Page (Keyboard) */
        0x19, 0xe0,
        0x29, 0xe7,
        0x15, 0x00,
        0x25, 0x01,
        0x75, 0x01,
        0x95, 0x08,
        0x81, 0x02,       /* Eight modifier input bits */
        0x95, 0x01,
        0x75, 0x08,
        0x81, 0x01,       /* Reserved input byte */
        0x95, 0x05,
        0x75, 0x01,
        0x05, 0x08,
        0x19, 0x01,
        0x29, 0x05,
        0x91, 0x02,       /* LED output bits do not affect input size */
        0x95, 0x01,
        0x75, 0x03,
        0x91, 0x01,
        0x95, 0x06,
        0x75, 0x08,
        0x15, 0x00,
        0x25, 0x65,
        0x05, 0x07,
        0x19, 0x00,
        0x29, 0x65,
        0x81, 0x00,       /* Six keycode input bytes */
        0xc0
    };
    static const uint8_t keyDown[] = {
        0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    APPLE_HID_INPUT_LAYOUT layout;
    uint8_t reportId = 99;
    size_t expectedLength = 0;

    assert(AppleHidBuildInputLayout(descriptor, sizeof(descriptor), &layout) ==
           AppleHidReportSuccess);
    assert(AppleHidValidateInputReportWithLayout(
               &layout, keyDown, sizeof(keyDown), &reportId,
               &expectedLength) == AppleHidReportSuccess);
    assert(reportId == 0 && expectedLength == 8);
    assert(AppleHidValidateInputReportWithLayout(
               &layout, keyDown, sizeof(keyDown) - 1, &reportId,
               &expectedLength) == AppleHidReportInvalidReport);
    assert(expectedLength == 8);
}

static void
TestInvalidInputLayouts(void)
{
    static const uint8_t noInput[] = { 0x75, 0x08, 0x95, 0x01 };
    static const uint8_t zeroSizedInput[] = {
        0x75, 0x00, 0x95, 0x01, 0x81, 0x02
    };
    static const uint8_t zeroReportId[] = {
        0x85, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02
    };
    static const uint8_t popWithoutPush[] = { 0xb4 };
    static const uint8_t pushWithPayload[] = { 0xa5, 0x00 };
    APPLE_HID_INPUT_LAYOUT layout;

    assert(AppleHidBuildInputLayout(noInput, sizeof(noInput), &layout) ==
           AppleHidReportInvalidDescriptor);
    assert(AppleHidBuildInputLayout(zeroSizedInput, sizeof(zeroSizedInput),
                                    &layout) ==
           AppleHidReportInvalidDescriptor);
    assert(AppleHidBuildInputLayout(zeroReportId, sizeof(zeroReportId),
                                    &layout) ==
           AppleHidReportInvalidDescriptor);
    assert(AppleHidBuildInputLayout(popWithoutPush, sizeof(popWithoutPush),
                                    &layout) ==
           AppleHidReportInvalidDescriptor);
    assert(AppleHidBuildInputLayout(pushWithPayload, sizeof(pushWithPayload),
                                    &layout) ==
           AppleHidReportInvalidDescriptor);
}

int
main(void)
{
    TestReportIdDescriptor();
    TestNoReportId();
    TestLongAndMalformedItems();
    TestExactInputLengths();
    TestInputWithoutReportId();
    TestBootKeyboardInputAndLedOutput();
    TestInvalidInputLayouts();
    puts("AppleHidReport tests passed");
    return 0;
}
