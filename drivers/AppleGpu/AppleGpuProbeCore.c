/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* See AppleGpuProbeCore.h for the contract and citations. */

#include "AppleGpuProbeCore.h"

static int VersionEquals(const AppleGpuFirmwareVersion *Version,
                         const uint32_t *Expected, size_t ExpectedLength)
{
    size_t index;

    if (Version->NumLength != ExpectedLength) {
        return 0;
    }
    for (index = 0; index < ExpectedLength; index++) {
        if (Version->Num[index] != Expected[index]) {
            return 0;
        }
    }
    return 1;
}

int AppleGpuFirmwareCompatFold(const AppleGpuFirmwareVersion *Version,
                               uint32_t OutTriple[3], int *OutExact)
{
    /* m1n1 src/kboot_gpu.c:704-715 fold table; tuples from src/firmware.c. */
    static const uint32_t V12_3_1[3] = {12u, 3u, 1u};
    static const uint32_t V13_5B4[4] = {13u, 4u, 98u, 4u};
    static const uint32_t V13_6_1[3] = {13u, 6u, 1u};
    size_t index;

    if (Version == NULL || OutTriple == NULL || OutExact == NULL) {
        return -1;
    }
    if (Version->NumLength == 0u ||
        Version->NumLength > APPLE_GPU_FW_NUM_MAX) {
        return -1;
    }

    if (VersionEquals(Version, V12_3_1, 3u)) {
        OutTriple[0] = 12u;
        OutTriple[1] = 3u;
        OutTriple[2] = 0u;
        *OutExact = 1;
        return 0;
    }
    if (VersionEquals(Version, V13_5B4, 4u) ||
        VersionEquals(Version, V13_6_1, 3u)) {
        OutTriple[0] = 13u;
        OutTriple[1] = 5u;
        OutTriple[2] = 0u;
        *OutExact = 1;
        return 0;
    }

    /* default: the version is its own compat (kboot_gpu.c:712-714). */
    for (index = 0; index < 3u; index++) {
        OutTriple[index] =
            (index < Version->NumLength) ? Version->Num[index] : 0u;
    }
    *OutExact = (Version->NumLength <= 3u) ? 1 : 0;
    return 0;
}

AppleGpuProbeVerdict AppleGpuProbeEvaluate(const AppleGpuProbeInfo *Info)
{
    uint32_t compat[3];
    int exact = 0;

    if (Info == NULL) {
        return AppleGpuProbeRejectedArgument;
    }
    if (Info->ChipId != APPLE_GPU_T6020_CHIP_ID) {
        return AppleGpuProbeRejectedChipId;
    }
    if (Info->GpuGeneration != APPLE_GPU_T6020_GPU_GENERATION) {
        return AppleGpuProbeRejectedGeneration;
    }
    if (Info->GpuVariant != (uint32_t)APPLE_GPU_T6020_GPU_VARIANT) {
        return AppleGpuProbeRejectedVariant;
    }
    if (Info->NumClusters == 0u ||
        Info->NumClusters > APPLE_GPU_T6020_MAX_CLUSTERS) {
        return AppleGpuProbeRejectedClusterCount;
    }
    if (AppleGpuFirmwareCompatFold(&Info->OsFirmware, compat, &exact) != 0) {
        return AppleGpuProbeRejectedArgument;
    }
    if (!exact || compat[0] != APPLE_GPU_FW_COMPAT_MAJOR ||
        compat[1] != APPLE_GPU_FW_COMPAT_MINOR ||
        compat[2] != APPLE_GPU_FW_COMPAT_PATCH) {
        return AppleGpuProbeRejectedFirmware;
    }
    return AppleGpuProbeAccepted;
}

const char *AppleGpuProbeVerdictName(AppleGpuProbeVerdict Verdict)
{
    switch (Verdict) {
    case AppleGpuProbeAccepted:
        return "accepted";
    case AppleGpuProbeRejectedChipId:
        return "rejected-chip-id";
    case AppleGpuProbeRejectedGeneration:
        return "rejected-generation";
    case AppleGpuProbeRejectedVariant:
        return "rejected-variant";
    case AppleGpuProbeRejectedClusterCount:
        return "rejected-cluster-count";
    case AppleGpuProbeRejectedFirmware:
        return "rejected-firmware";
    case AppleGpuProbeRejectedArgument:
        return "rejected-argument";
    default:
        return "rejected-unknown";
    }
}
