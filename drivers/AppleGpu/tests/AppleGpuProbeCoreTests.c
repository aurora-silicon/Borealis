/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Host tests for AppleGpuProbeCore (see run-host-tests.sh). */

#include "../AppleGpuProbeCore.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_failures++;                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

static AppleGpuFirmwareVersion MakeVersion(uint32_t a, uint32_t b,
                                           uint32_t c, uint32_t d,
                                           size_t length)
{
    AppleGpuFirmwareVersion version;

    memset(&version, 0, sizeof(version));
    version.Num[0] = a;
    version.Num[1] = b;
    version.Num[2] = c;
    version.Num[3] = d;
    version.NumLength = length;
    return version;
}

static AppleGpuProbeInfo MakeJ414sInfo(void)
{
    AppleGpuProbeInfo info;

    memset(&info, 0, sizeof(info));
    info.ChipId = APPLE_GPU_T6020_CHIP_ID;
    info.GpuGeneration = APPLE_GPU_T6020_GPU_GENERATION;
    info.GpuVariant = (uint32_t)APPLE_GPU_T6020_GPU_VARIANT;
    info.NumClusters = 2u;
    info.OsFirmware = MakeVersion(13u, 5u, 0u, 0u, 3u);
    return info;
}

static void TestFoldReleaseIdentity(void)
{
    AppleGpuFirmwareVersion version = MakeVersion(13u, 5u, 0u, 0u, 3u);
    uint32_t triple[3];
    int exact = 0;

    CHECK(AppleGpuFirmwareCompatFold(&version, triple, &exact) == 0);
    CHECK(exact == 1);
    CHECK(triple[0] == 13u && triple[1] == 5u && triple[2] == 0u);
}

static void TestFoldBeta4AndThirteenSixOne(void)
{
    /* m1n1 kboot_gpu.c:708-710: V13_5B4 and V13_6_1 -> V13_5. */
    AppleGpuFirmwareVersion beta4 = MakeVersion(13u, 4u, 98u, 4u, 4u);
    AppleGpuFirmwareVersion v1361 = MakeVersion(13u, 6u, 1u, 0u, 3u);
    uint32_t triple[3];
    int exact = 0;

    CHECK(AppleGpuFirmwareCompatFold(&beta4, triple, &exact) == 0);
    CHECK(exact == 1);
    CHECK(triple[0] == 13u && triple[1] == 5u && triple[2] == 0u);

    CHECK(AppleGpuFirmwareCompatFold(&v1361, triple, &exact) == 0);
    CHECK(exact == 1);
    CHECK(triple[0] == 13u && triple[1] == 5u && triple[2] == 0u);
}

static void TestFoldTwelveThreeOne(void)
{
    /* m1n1 kboot_gpu.c:705-707: V12_3_1 -> V12_3 {12,3,0}. */
    AppleGpuFirmwareVersion version = MakeVersion(12u, 3u, 1u, 0u, 3u);
    uint32_t triple[3];
    int exact = 0;

    CHECK(AppleGpuFirmwareCompatFold(&version, triple, &exact) == 0);
    CHECK(exact == 1);
    CHECK(triple[0] == 12u && triple[1] == 3u && triple[2] == 0u);
}

static void TestFoldUnfoldedBetaIsInexact(void)
{
    /* 13.5 beta5 {13,4,98,5} has no fold entry: it stays itself, and a
     * triple cannot represent it — the gate must treat it as unsupported.
     */
    AppleGpuFirmwareVersion beta5 = MakeVersion(13u, 4u, 98u, 5u, 4u);
    uint32_t triple[3];
    int exact = 1;

    CHECK(AppleGpuFirmwareCompatFold(&beta5, triple, &exact) == 0);
    CHECK(exact == 0);
}

static void TestFoldRejectsInvalidLengths(void)
{
    AppleGpuFirmwareVersion zero = MakeVersion(0u, 0u, 0u, 0u, 0u);
    AppleGpuFirmwareVersion five = MakeVersion(1u, 2u, 3u, 4u, 5u);
    uint32_t triple[3];
    int exact = 0;

    CHECK(AppleGpuFirmwareCompatFold(&zero, triple, &exact) == -1);
    CHECK(AppleGpuFirmwareCompatFold(&five, triple, &exact) == -1);
    CHECK(AppleGpuFirmwareCompatFold(NULL, triple, &exact) == -1);
}

static void TestProbeAcceptsJ414s(void)
{
    AppleGpuProbeInfo info = MakeJ414sInfo();

    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeAccepted);

    /* Single-cluster harvest configurations stay within max_num_clusters. */
    info.NumClusters = 1u;
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeAccepted);

    /* Folded firmware versions are equally acceptable. */
    info = MakeJ414sInfo();
    info.OsFirmware = MakeVersion(13u, 6u, 1u, 0u, 3u);
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeAccepted);
    info.OsFirmware = MakeVersion(13u, 4u, 98u, 4u, 4u);
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeAccepted);
}

static void TestProbeRejectsEverythingElse(void)
{
    AppleGpuProbeInfo info;

    CHECK(AppleGpuProbeEvaluate(NULL) == AppleGpuProbeRejectedArgument);

    info = MakeJ414sInfo();
    info.ChipId = 0x6021u; /* T6021 / M2 Max: not this machine */
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedChipId);

    info = MakeJ414sInfo();
    info.GpuGeneration = 13u;
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedGeneration);

    info = MakeJ414sInfo();
    info.GpuVariant = (uint32_t)'G';
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedVariant);

    info = MakeJ414sInfo();
    info.NumClusters = 0u;
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedClusterCount);
    info.NumClusters = 3u;
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedClusterCount);

    /* Firmware drift fails closed: 13.4, 13.5 beta5, 14.0, and malformed. */
    info = MakeJ414sInfo();
    info.OsFirmware = MakeVersion(13u, 4u, 0u, 0u, 3u);
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedFirmware);
    info.OsFirmware = MakeVersion(13u, 4u, 98u, 5u, 4u);
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedFirmware);
    info.OsFirmware = MakeVersion(14u, 0u, 0u, 0u, 3u);
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedFirmware);
    info.OsFirmware = MakeVersion(13u, 5u, 0u, 0u, 0u);
    CHECK(AppleGpuProbeEvaluate(&info) == AppleGpuProbeRejectedArgument);
}

static void TestVerdictNames(void)
{
    CHECK(strcmp(AppleGpuProbeVerdictName(AppleGpuProbeAccepted),
                 "accepted") == 0);
    CHECK(strcmp(AppleGpuProbeVerdictName(AppleGpuProbeRejectedFirmware),
                 "rejected-firmware") == 0);
    CHECK(strcmp(AppleGpuProbeVerdictName((AppleGpuProbeVerdict)999),
                 "rejected-unknown") == 0);
}

int main(void)
{
    TestFoldReleaseIdentity();
    TestFoldBeta4AndThirteenSixOne();
    TestFoldTwelveThreeOne();
    TestFoldUnfoldedBetaIsInexact();
    TestFoldRejectsInvalidLengths();
    TestProbeAcceptsJ414s();
    TestProbeRejectsEverythingElse();
    TestVerdictNames();

    if (g_failures != 0) {
        fprintf(stderr, "AppleGpuProbeCore tests: %d failure(s)\n",
                g_failures);
        return 1;
    }
    printf("AppleGpuProbeCore tests: all passed\n");
    return 0;
}
