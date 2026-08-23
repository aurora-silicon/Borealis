/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * AppleGpuProbeCore — fail-closed T6020 (J414s) AGX probe gate.
 *
 * This is the first file of the future AppleGpu render-node KMD: the rule
 * that decides whether the driver is allowed to touch the GPU at all.  It
 * accepts exactly the one hardware/firmware combination the open Asahi
 * stack supports for this machine and rejects everything else, including
 * "close" firmware versions, so that an OS or firmware drift can never be
 * papered over by a hopeful driver.
 *
 * Contract sources (see drivers/AppleAgxGpu/README.md section 4):
 *  - chip identity: linux-asahi drivers/gpu/drm/asahi/hw/t602x.rs:164-179
 *    (chip_id 0x6020, GpuVariant::S, max_num_clusters 2) and t602x.rs:51
 *    (generation G14 inherited).
 *  - the single supported firmware pairing for T602x is G14X + V13_5:
 *    linux-asahi rust/macros/versions.rs:92-105 (built combos) and
 *    drivers/gpu/drm/asahi/driver.rs:203-205 (T602x -> GpuManagerG14XV13_5).
 *  - firmware-compat folding: m1n1 src/kboot_gpu.c:704-715 — V12_3_1 folds
 *    to V12_3, V13_5B4 and V13_6_1 fold to V13_5, everything else is its
 *    own compat.  Version number tuples from m1n1 src/firmware.c:
 *    V12_3 {12,3,0}, V12_3_1 {12,3,1}, V13_5B4 {13,4,98,4},
 *    V13_5 {13,5,0} (firmware.c:121), V13_6_1 {13,6,1} (firmware.c:123).
 *
 * Pure C11, no OS headers; host-tested by tests/AppleGpuProbeCoreTests.c.
 */

#ifndef APPLE_GPU_PROBE_CORE_H
#define APPLE_GPU_PROBE_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum firmware version tuple length used by m1n1's fw_versions table
 * (src/firmware.c: 3 for releases, 4 for betas). */
#define APPLE_GPU_FW_NUM_MAX 4u

/* The one accepted platform, from hw/t602x.rs:164-179 and t602x.rs:51. */
#define APPLE_GPU_T6020_CHIP_ID 0x6020u
#define APPLE_GPU_T6020_GPU_GENERATION 14u
#define APPLE_GPU_T6020_GPU_VARIANT 'S'
#define APPLE_GPU_T6020_MAX_CLUSTERS 2u

/* The one accepted firmware compat triple (m1n1 src/firmware.c:121). */
#define APPLE_GPU_FW_COMPAT_MAJOR 13u
#define APPLE_GPU_FW_COMPAT_MINOR 5u
#define APPLE_GPU_FW_COMPAT_PATCH 0u

typedef struct AppleGpuFirmwareVersion {
    uint32_t Num[APPLE_GPU_FW_NUM_MAX];
    size_t NumLength; /* 1..4 valid entries in Num */
} AppleGpuFirmwareVersion;

typedef struct AppleGpuProbeInfo {
    uint32_t ChipId;
    uint32_t GpuGeneration;
    uint32_t GpuVariant;  /* ASCII letter, e.g. 'G', 'S', 'C', 'D' */
    uint32_t NumClusters; /* discovered cluster count */
    AppleGpuFirmwareVersion OsFirmware; /* from ADT /chosen firmware-version */
} AppleGpuProbeInfo;

typedef enum AppleGpuProbeVerdict {
    AppleGpuProbeAccepted = 0,
    AppleGpuProbeRejectedChipId = 1,
    AppleGpuProbeRejectedGeneration = 2,
    AppleGpuProbeRejectedVariant = 3,
    AppleGpuProbeRejectedClusterCount = 4,
    AppleGpuProbeRejectedFirmware = 5,
    AppleGpuProbeRejectedArgument = 6,
} AppleGpuProbeVerdict;

/*
 * Fold an OS firmware version tuple into the firmware-compat tuple exactly
 * as m1n1 does for the GPU node (src/kboot_gpu.c:704-715):
 *   {12,3,1}      -> {12,3,0}   (V12_3_1 -> V12_3)
 *   {13,4,98,4}   -> {13,5,0}   (V13_5B4 -> V13_5)
 *   {13,6,1}      -> {13,5,0}   (V13_6_1 -> V13_5)
 *   anything else -> itself (truncated/padded to a triple only when the
 *                    input already has exactly 3 entries; longer tuples
 *                    stay themselves and are reported as 3 leading
 *                    entries plus a nonzero remainder flag via the return)
 *
 * Returns 0 on success and writes OutTriple[3]; returns -1 for invalid
 * input (NumLength of 0 or > APPLE_GPU_FW_NUM_MAX).  *OutExact is set to 1
 * when the folded tuple fully represents the input (release tuples and the
 * folded betas), 0 when the input carried extra entries that a triple
 * cannot represent (unfolded betas) — callers must treat OutExact == 0 as
 * "not a supported compat" rather than trusting the leading triple.
 */
int AppleGpuFirmwareCompatFold(const AppleGpuFirmwareVersion *Version,
                               uint32_t OutTriple[3], int *OutExact);

/*
 * The fail-closed gate.  Returns AppleGpuProbeAccepted only for
 * (chip 0x6020, generation 14, variant 'S', 1..2 clusters,
 *  folded firmware-compat == {13,5,0} with an exact fold).
 * The first failing check in the order above decides the verdict.
 */
AppleGpuProbeVerdict AppleGpuProbeEvaluate(const AppleGpuProbeInfo *Info);

/* Human-readable verdict name for logs; never returns NULL. */
const char *AppleGpuProbeVerdictName(AppleGpuProbeVerdict Verdict);

#ifdef __cplusplus
}
#endif

#endif /* APPLE_GPU_PROBE_CORE_H */
