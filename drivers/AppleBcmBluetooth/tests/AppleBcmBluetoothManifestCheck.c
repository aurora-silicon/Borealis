/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Parse a manifest file with the SAME AppleBcmBtParseManifestEx() the driver
 * runs in the kernel, and report the verdict on stdout.
 *
 * This is the Bluetooth twin of drivers/AppleBcmWifi/tests/
 * AppleBcmWifiManifestCheck.c, and it exists for a measured reason. On
 * 2026-07-31 the staged device manifest was accepted by the Wi-Fi parser and
 * rejected by the Bluetooth one, because only the Wi-Fi parser decoded the
 * "\\" escapes in the NT-form per-role paths. Nothing tested the Bluetooth
 * parser against the file the generator actually emits, so the disagreement
 * was invisible until the controller failed to start on hardware. A Python
 * mirror of the C rules would have been a second source of truth that drifts;
 * the C code is used as the oracle instead.
 *
 * Usage:  AppleBcmBluetoothManifestCheck <manifest.json> [live-stepping live-vendor]
 * Exit:   0 = accepted, 1 = rejected (named reason on stdout), 2 = usage/IO.
 *
 * It prints the resolved path for every role, whether that path is absolute
 * NT form or relative to the package directory, and -- when a live OTP pair is
 * supplied -- the provenance verdict. Those are exactly the three things
 * AppleBcmBtResolveFirmwareManifest acts on.
 */

#include "../AppleBcmBluetoothManifest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
PrintEntry(const char *Role, const APPLE_BCM_BT_MANIFEST_ENTRY *Entry)
{
    printf("PATH %s %s\n", Role, Entry->Path);
    printf("FORM %s %s\n", Role,
           AppleBcmBtManifestPathIsAbsolute(Entry->Path) ? "absolute-nt"
                                                         : "package-relative");
    printf("NAME %s %s\n", Role, Entry->SourceName);
    printf("SHA %s %s\n", Role, Entry->Sha256Hex);
}

int
main(int argc, char **argv)
{
    APPLE_BCM_BT_MANIFEST manifest;
    APPLE_BCM_BT_MANIFEST_REJECT reject;
    char *buffer;
    long length;
    size_t readBytes;
    FILE *file;

    if (argc != 2 && argc != 4) {
        fprintf(stderr,
                "usage: %s <manifest.json> [live-stepping live-vendor]\n",
                argv[0]);
        return 2;
    }
    file = fopen(argv[1], "rb");
    if (file == NULL) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return 2;
    }
    length = ftell(file);
    if (length < 0) {
        fclose(file);
        return 2;
    }
    rewind(file);
    buffer = (char *)malloc((size_t)length + 1u);
    if (buffer == NULL) {
        fclose(file);
        return 2;
    }
    readBytes = fread(buffer, 1, (size_t)length, file);
    fclose(file);
    buffer[readBytes] = '\0';

    memset(&manifest, 0, sizeof(manifest));
    memset(&reject, 0, sizeof(reject));
    if (!AppleBcmBtParseManifestEx(buffer, readBytes, &manifest, &reject)) {
        printf("REJECTED reason=%u role=%u\n", (unsigned)reject.Reason,
               (unsigned)reject.Role);
        printf("REASON %s\n", AppleBcmBtManifestRejectReasonName(reject.Reason));
        printf("ROLE %s\n", AppleBcmBtManifestRoleName(reject.Role));
        free(buffer);
        return 1;
    }
    free(buffer);

    printf("ACCEPTED\n");
    printf("OTP %s %s\n", manifest.OtpStepping, manifest.OtpVendor);
    PrintEntry("bluetooth_firmware", &manifest.Firmware);
    PrintEntry("bluetooth_ptb", &manifest.Ptb);
    PrintEntry("bluetooth_taurus_bf_calibration",
               &manifest.BeamformingCalibration);
    PrintEntry("bluetooth_taurus_calibration", &manifest.Calibration);

    if (argc == 4) {
        int matches = AppleBcmBtManifestMatchesOtp(&manifest, argv[2], argv[3]);

        printf("PROVENANCE %s live=%s/%s\n", matches ? "MATCH" : "MISMATCH",
               argv[2], argv[3]);
        if (!matches)
            return 1;
    }
    return 0;
}
