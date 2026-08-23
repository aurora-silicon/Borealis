/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleBcmWifiCore.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond, msg)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static size_t
WriteSysVendorTlv(uint8_t *page, size_t offset, const char *chip,
                  const char *board)
{
    size_t chipLen = strlen(chip);
    size_t boardLen = strlen(board);
    size_t payloadLen = 4 + chipLen + 1 + boardLen + 1;

    page[offset] = 0x15; /* OTP_TYPE_SYS_VENDOR */
    page[offset + 1] = (uint8_t)payloadLen;
    page[offset + 2] = 0x08;
    page[offset + 3] = 0x00;
    page[offset + 4] = 0x00;
    page[offset + 5] = 0x00;
    memcpy(page + offset + 6, chip, chipLen);
    page[offset + 6 + chipLen] = 0;
    memcpy(page + offset + 6 + chipLen + 1, board, boardLen);
    page[offset + 6 + chipLen + 1 + boardLen] = 0;
    return 2 + payloadLen;
}

static void
TestDocumentedOffsetHit(void)
{
    uint8_t page[512];
    struct apple_bcm_wifi_otp_identity id;

    memset(page, 0, sizeof(page));
    /* Junk bytes before the documented offset must not be mistaken for a
     * TLV chain starting at 0 -- this is the bug this project's own
     * capture script avoids by trying the documented offset directly,
     * rather than walking from byte 0. */
    memset(page, 0xaa, APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET);
    WriteSysVendorTlv(page, APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET, "s=c",
                      "M=WLMT V=u m=4.3");

    CHECK(AppleBcmWifiParseWifiOtpPage(page, sizeof(page), &id) == 1,
          "documented-offset TLV parses even with unrelated bytes before it");
    CHECK(strcmp(id.wifi_module, "WLMT") == 0, "module selector M= extracted");
    CHECK(strcmp(id.wifi_vendor, "u") == 0, "vendor selector V= extracted");
    CHECK(strcmp(id.wifi_version, "4.3") == 0, "version selector m= extracted");
    CHECK(id.tlv_offset == APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET,
          "tlv_offset records the documented offset");
}

static void
TestBoundedScanFallback(void)
{
    uint8_t page[512];
    struct apple_bcm_wifi_otp_identity id;

    memset(page, 0, sizeof(page));
    /* Nothing at the documented offset; a unique TLV elsewhere is still
     * found by the bounded scan. */
    WriteSysVendorTlv(page, 0x40, "s=c", "M=X0 V=u m=1.1");

    CHECK(AppleBcmWifiParseWifiOtpPage(page, sizeof(page), &id) == 1,
          "bounded scan finds a unique TLV away from the documented offset");
    CHECK(strcmp(id.wifi_module, "X0") == 0, "module selector via scan");
    CHECK(id.tlv_offset == 0x40, "tlv_offset records the scan hit");
}

static void
TestAmbiguousScanFailsClosed(void)
{
    uint8_t page[512];
    struct apple_bcm_wifi_otp_identity id;
    size_t next;

    memset(page, 0, sizeof(page));
    next = WriteSysVendorTlv(page, 0x40, "s=c", "M=X0 V=u m=1.1");
    WriteSysVendorTlv(page, 0x40 + next + 4, "s=c", "M=X2 V=u m=1.1");

    CHECK(AppleBcmWifiParseWifiOtpPage(page, sizeof(page), &id) == 0,
          "two candidate TLVs is ambiguous and fails closed");
}

static void
TestAbsentTlvFailsClosed(void)
{
    uint8_t page[512];
    struct apple_bcm_wifi_otp_identity id;

    memset(page, 0, sizeof(page));
    CHECK(AppleBcmWifiParseWifiOtpPage(page, sizeof(page), &id) == 0,
          "an all-zero page has no SYS_VENDOR TLV and fails closed");
}

static void
TestMissingSelectorFailsClosed(void)
{
    uint8_t page[512];
    struct apple_bcm_wifi_otp_identity id;

    memset(page, 0, sizeof(page));
    /* Board params missing the mandatory 'm=' version selector. */
    WriteSysVendorTlv(page, APPLE_BCM_WIFI_OTP_WIFI_DOC_OFFSET, "s=c",
                      "M=WLMT V=u");
    CHECK(AppleBcmWifiParseWifiOtpPage(page, sizeof(page), &id) == 0,
          "a TLV missing the mandatory m= selector fails closed");
}

static void
TestBluetoothOtp(void)
{
    uint8_t otp[0xe0];
    char stepping[8];
    char vendor[8];

    memset(otp, 0, sizeof(otp));
    WriteSysVendorTlv(otp, 0, "s=c", "V=u");
    CHECK(AppleBcmWifiParseBluetoothOtp(otp, sizeof(otp), stepping,
                                       sizeof(stepping), vendor,
                                       sizeof(vendor)) == 1,
          "bluetooth OTP (chain starting at byte 0) parses");
    CHECK(strcmp(stepping, "c") == 0, "bluetooth stepping (chip s=) extracted");
    CHECK(strcmp(vendor, "u") == 0, "bluetooth vendor (board V=) extracted");
}

int
main(void)
{
    TestDocumentedOffsetHit();
    TestBoundedScanFallback();
    TestAmbiguousScanFailsClosed();
    TestAbsentTlvFailsClosed();
    TestMissingSelectorFailsClosed();
    TestBluetoothOtp();

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("AppleBcmWifiOtpTests: all tests passed\n");
    return 0;
}
