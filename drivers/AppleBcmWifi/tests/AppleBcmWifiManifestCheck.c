/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Parse a manifest file with the SAME AppleBcmWifiManifestParse() the driver
 * runs in the kernel, and report the verdict on stdout.
 *
 * This exists so the offline generator
 * (tools/make-j414s-wireless-device-manifest.py) can be tested against the real
 * parser rather than against a Python re-implementation of it. A Python mirror
 * of a C validator is exactly the kind of second source of truth that drifts;
 * this makes the C code itself the oracle.
 *
 * Usage:  AppleBcmWifiManifestCheck <manifest.json>
 * Exit:   0 = accepted, 1 = rejected (reason on stdout), 2 = usage/IO error.
 *
 * It additionally prints the resolved path for every role it accepted, so a
 * test can assert the driver would open the paths the generator intended --
 * the field AppleBcmWifiOpenBlobPath() hands straight to ZwCreateFile.
 */

#include "AppleBcmWifiCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const kRoleNames[APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT] = {
    "wifi_firmware",
    "wifi_nvram",
    "wifi_clm",
    "wifi_txcap",
    "wifi_calibration_msf",
    "wifi_signature",
    "bluetooth_firmware",
    "bluetooth_ptb",
    "bluetooth_taurus_bf_calibration",
    "bluetooth_taurus_calibration",
};

int
main(int argc, char **argv)
{
    struct apple_bcm_wifi_manifest manifest;
    char error[APPLE_BCM_WIFI_MANIFEST_ERROR_MAX];
    char *buffer;
    long length;
    size_t read_bytes;
    FILE *file;
    size_t role;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <manifest.json>\n", argv[0]);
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
    read_bytes = fread(buffer, 1, (size_t)length, file);
    fclose(file);
    buffer[read_bytes] = '\0';

    memset(error, 0, sizeof(error));
    memset(&manifest, 0, sizeof(manifest));
    if (!AppleBcmWifiManifestParse(buffer, read_bytes, &manifest, error,
                                   sizeof(error))) {
        printf("REJECTED: %s\n", error);
        free(buffer);
        return 1;
    }
    free(buffer);

    printf("ACCEPTED\n");
    for (role = 0; role < APPLE_BCM_WIFI_MANIFEST_ROLE_COUNT; role++) {
        const struct apple_bcm_wifi_manifest_file *entry =
            AppleBcmWifiManifestGetFile(
                &manifest, (enum apple_bcm_wifi_manifest_role)role);
        if (entry == NULL)
            continue;
        printf("PATH %s %s\n", kRoleNames[role], entry->path);
    }
    printf("OTP %s %s %s %s\n", manifest.otp_wifi_chip_revision,
           manifest.otp_wifi_module, manifest.otp_wifi_vendor,
           manifest.otp_wifi_version);
    return 0;
}
