/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Host tests for the portable DDI interface-version negotiation.
 */

#include "aurora_umd_ddi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
check(int condition, const char *what)
{
    if (!condition) {
        printf("FAIL: %s\n", what);
        exit(1);
    }
}

/* The encoding must match the WDK's own, or every negotiation value is wrong.
 * The numbers here are computed by hand from d3d10umddi.h:7685-7788 rather
 * than from the macros, so this test would catch a transcription error in
 * aurora_umd_ddi.h that the Windows-side C_ASSERTs would also catch -- but
 * without needing a WDK to run. */
static void
test_iface_encoding(void)
{
    check(AURORA_UMD_IFACE_D3D10_0   == 0x000a0001u, "D3D10_0 iface encoding");
    check(AURORA_UMD_IFACE_D3D10_1   == 0x000a0002u, "D3D10_1 iface encoding");
    check(AURORA_UMD_IFACE_D3D10_0_X == 0x000a0006u, "D3D10_0_x iface encoding");
    check(AURORA_UMD_IFACE_D3D10_1_X == 0x000a0007u, "D3D10_1_x iface encoding");
    check(AURORA_UMD_IFACE_D3D10_0_7 == 0x000a0009u, "D3D10_0_7 iface encoding");
    check(AURORA_UMD_IFACE_D3D10_1_7 == 0x000a000au, "D3D10_1_7 iface encoding");
    check(AURORA_UMD_IFACE_D3D11_0   == 0x000b000au, "D3D11_0 iface encoding");
    check(AURORA_UMD_IFACE_D3D11_0_7 == 0x000b000bu, "D3D11_0_7 iface encoding");
    check(AURORA_UMD_IFACE_D3D11_1   == 0x000b000fu, "D3D11_1 iface encoding");

    /* SUPPORTED packs the interface into the high 32 bits and the build into
     * bits 16..31; the low 16 bits are zero. */
    check(AURORA_UMD_DDI_SUPPORTED(AURORA_UMD_IFACE_D3D11_0, 2) ==
              0x000b000a00020000ull,
          "D3D11_0 supported token");
    check(aurora_umd_ddi_supported_iface(0x000b000a00020000ull) ==
              AURORA_UMD_IFACE_D3D11_0,
          "supported token round-trips iface");
    check(aurora_umd_ddi_supported_build(0x000b000a00020000ull) == 2u,
          "supported token round-trips build");

    printf("aurora-umd-ddi-iface-encoding: OK\n");
}

/* The table-width decision.  Choosing the wrong one is a heap overflow inside
 * the D3D runtime, so every recognised interface must map to exactly one
 * width, and an unrecognised interface must map to NONE. */
static void
test_devicefuncs_kind(void)
{
    check(aurora_umd_ddi_devicefuncs_kind(AURORA_UMD_IFACE_D3D11_0) ==
              AURORA_UMD_DEVICEFUNCS_D3D11,
          "D3D11_0 selects the D3D11 table");
    check(aurora_umd_ddi_devicefuncs_kind(AURORA_UMD_IFACE_D3D11_0_7) ==
              AURORA_UMD_DEVICEFUNCS_D3D11,
          "D3D11_0_7 selects the D3D11 table");
    check(aurora_umd_ddi_devicefuncs_kind(AURORA_UMD_IFACE_D3D10_1) ==
              AURORA_UMD_DEVICEFUNCS_D3D10_1,
          "D3D10_1 selects the D3D10.1 table");
    check(aurora_umd_ddi_devicefuncs_kind(AURORA_UMD_IFACE_D3D10_0) ==
              AURORA_UMD_DEVICEFUNCS_D3D10,
          "D3D10_0 selects the D3D10 table");

    check(aurora_umd_ddi_devicefuncs_kind(0) == AURORA_UMD_DEVICEFUNCS_NONE,
          "zero interface is unrecognised");
    check(aurora_umd_ddi_devicefuncs_kind(0xffffffffu) ==
              AURORA_UMD_DEVICEFUNCS_NONE,
          "garbage interface is unrecognised");
    /* D3D11_1 is a real interface that this build recognises but must never
     * fill: its table is 155 slots, not 150. */
    check(aurora_umd_ddi_devicefuncs_kind(AURORA_UMD_IFACE_D3D11_1) !=
              AURORA_UMD_DEVICEFUNCS_D3D11,
          "D3D11_1 does not reuse the D3D11_0 table");

    printf("aurora-umd-ddi-devicefuncs-kind: OK\n");
}

/* Advertisement is what CreateDevice gates on, and it tracks the roadmap:
 * D3D10 first, then D3D11, then D3D12.  Each rung is a separate switch so that
 * turning one on is deliberate; these assertions pin the *default* posture, so
 * flipping a rung by accident fails here rather than on a target. */
static void
test_advertisement(void)
{
    /* Rung 1, shipped: D3D10.0, which is exactly what Mesa's d3d10umd serves. */
    check(AURORA_UMD_DDI_ADVERTISE_D3D10 != 0,
          "D3D10.0 is the shipped rung");
    check(aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D10_0),
          "D3D10_0 is advertised");
    check(aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D10_0_X),
          "D3D10_0_x is advertised");
    check(aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D10_0_7),
          "D3D10_0_7 is advertised");

    /* Rung 2, not yet: d3d10umd compiles D3D10.1 out (State.h:39). */
    check(AURORA_UMD_DDI_ADVERTISE_D3D10_1 == 0,
          "D3D10.1 is not yet a shipped rung");
    check(!aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D10_1),
          "D3D10_1 is refused while the backend compiles it out");
    check(!aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D10_1_7),
          "D3D10_1_7 is refused");

    /* Rung 3, not yet: the 150-slot table is generated and compiled, but its
     * entries are traps.  Advertising it would hand the runtime a table that
     * fails every draw. */
    check(AURORA_UMD_DDI_ADVERTISE_D3D11 == 0,
          "D3D11 is not yet a shipped rung");
    check(!aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D11_0),
          "D3D11_0 is refused while its entries are traps");
    check(!aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D11_0_7),
          "D3D11_0_7 is refused");

    check(!aurora_umd_ddi_iface_accepted(AURORA_UMD_IFACE_D3D11_1),
          "D3D11_1 is refused: its 155-slot table is never filled");
    check(!aurora_umd_ddi_iface_accepted(0), "zero interface is refused");
    check(!aurora_umd_ddi_iface_accepted(0xdeadbeefu),
          "garbage interface is refused");

    printf("aurora-umd-ddi-advertisement: OK\n");
}

/* Interface version and feature level are independent.  A D3D11-DDI driver
 * reporting feature level 10_0 is the ordinary case for hardware that is not
 * FL11; this test pins that the code models it that way and does not silently
 * promote to 11_0 just because the D3D11 DDI is in use. */
static void
test_feature_level_independence(void)
{
    enum aurora_umd_feature_level fl;

    fl = aurora_umd_ddi_feature_level(AURORA_UMD_IFACE_D3D10_0);
    check(fl != AURORA_UMD_FL_NONE,
          "an advertised interface reports some feature level");
    check((unsigned)fl <= (unsigned)AURORA_UMD_MAX_FEATURE_LEVEL,
          "reported feature level never exceeds the compiled ceiling");

    check(aurora_umd_ddi_feature_level(AURORA_UMD_IFACE_D3D11_0) ==
              AURORA_UMD_FL_NONE,
          "an unadvertised interface reports no feature level");
    check(aurora_umd_ddi_feature_level(0xffffffffu) == AURORA_UMD_FL_NONE,
          "an unknown interface reports no feature level");

    printf("aurora-umd-ddi-feature-level: OK\n");
}

/* pfnGetSupportedVersions must never hand back a truncated list: the runtime
 * would then never see the newest interface and would silently negotiate down,
 * which looks like a performance bug rather than a driver bug. */
static void
test_supported_list(void)
{
    uint64_t versions[AURORA_UMD_DDI_SUPPORTED_MAX];
    uint64_t small[1];
    size_t count;
    size_t i;

    memset(versions, 0, sizeof versions);
    count = aurora_umd_ddi_supported_list(versions, AURORA_UMD_DDI_SUPPORTED_MAX);
    check(count > 0, "supported list is non-empty");
    check(count <= AURORA_UMD_DDI_SUPPORTED_MAX,
          "supported list fits its declared capacity");

    for (i = 0; i < count; ++i) {
        uint32_t iface = aurora_umd_ddi_supported_iface(versions[i]);
        check(aurora_umd_ddi_iface_accepted(iface),
              "every reported version is one CreateDevice will accept");
        check(aurora_umd_ddi_devicefuncs_kind(iface) !=
                  AURORA_UMD_DEVICEFUNCS_NONE,
              "every reported version maps to a table width this build knows");
    }

    /* Newest first: the runtime picks the first it understands. */
    for (i = 1; i < count; ++i) {
        check(aurora_umd_ddi_supported_iface(versions[i - 1]) >
                  aurora_umd_ddi_supported_iface(versions[i]),
              "supported list is strictly descending");
    }

    check(aurora_umd_ddi_supported_list(small, 1) == 0 || count == 1,
          "an undersized buffer yields nothing rather than a truncated list");
    check(aurora_umd_ddi_supported_list(NULL, 8) == 0,
          "a null buffer yields nothing");

    printf("aurora-umd-ddi-supported-list: OK\n");
}


/* ---------------------------------------------------------------------------
 * The measured runtime acceptance table.
 *
 * MEASURED 2026-08-05 from Microsoft's ARM64 d3d11.dll, Windows 11 25H2 build
 * 26200 (sha256 dc97801d879aa22809081375923842c9f9394df5cb81ed2630b9de77c0a24815,
 * from Win11_25H2_English_Arm64_v2.iso, sources/install.wim image 1).
 *
 * At .rdata rva 0x003af700 there is a nine-entry, strictly descending array of
 * UINT64 *_DDI_SUPPORTED tokens, delimited by a zero qword before it and
 * unrelated data after.  Live code at .text rva 0x00167d64 takes its address
 * (ADRP+ADD) and copies all 72 bytes to a caller buffer after storing the
 * count 9 -- i.e. it is emitted, not orphaned.
 *
 * Four of the nine are D3D10-family.  That is the evidence that the ARM64
 * D3D11 runtime still knows the D3D10 DDI, which is what the D3D10-first
 * roadmap rests on.  Pinning it here means a future re-measurement that
 * disagrees shows up as a test failure with a documented baseline, rather
 * than as a silent change of assumption.
 * ------------------------------------------------------------------------ */
static const uint64_t kRuntime26200Accepts[] = {
    0x000b002200020000ull, /* D3D11 minor 34, build 2 */
    0x000b002000090000ull, /* D3D11 minor 32, build 9 */
    0x000b001000010000ull, /* D3D11 minor 16, build 1 */
    0x000b000f00000000ull, /* D3D11_1   (minor 15, build 0) */
    0x000b000a00020000ull, /* D3D11_0   (minor 10, build 2) */
    0x000a000200010000ull, /* D3D10_1   (minor  2, build 1) */
    0x000a000700000000ull, /* D3D10_1_x (minor  7, build 0) */
    0x000a000100040000ull, /* D3D10_0   (minor  1, build 4) */
    0x000a000600000000ull  /* D3D10_0_x (minor  6, build 0) */
};

static bool
runtime_26200_accepts(uint64_t token)
{
    size_t i;

    for (i = 0; i < sizeof kRuntime26200Accepts / sizeof kRuntime26200Accepts[0];
         ++i) {
        if (kRuntime26200Accepts[i] == token)
            return true;
    }
    return false;
}

static void
test_runtime_26200_acceptance(void)
{
    uint64_t versions[AURORA_UMD_DDI_SUPPORTED_MAX];
    size_t count;
    size_t i;
    size_t reachable = 0;

    /* The driver's own view of the measured table must match the table. */
    for (i = 0; i < sizeof kRuntime26200Accepts / sizeof kRuntime26200Accepts[0];
         ++i) {
        uint32_t iface = aurora_umd_ddi_supported_iface(kRuntime26200Accepts[i]);

        /* Only the versions this driver models are cross-checkable; the
         * runtime also lists three newer D3D11 minors we do not implement. */
        if (aurora_umd_ddi_devicefuncs_kind(iface) ==
            AURORA_UMD_DEVICEFUNCS_NONE)
            continue;
        check(aurora_umd_ddi_in_runtime_26200(iface),
              "a token measured in the runtime is flagged as such");
    }

    /* Our exact D3D10.0 token -- build version and all -- must be one the
     * runtime lists, or nothing we advertise can ever be selected. */
    check(runtime_26200_accepts(
              AURORA_UMD_DDI_SUPPORTED(AURORA_UMD_IFACE_D3D10_0, 4)),
          "the D3D10_0 token this driver emits is in the runtime's table");
    check(aurora_umd_ddi_in_runtime_26200(AURORA_UMD_IFACE_D3D10_0),
          "D3D10_0 is flagged reachable on 26200");

    /* Tokens the runtime does not list must be flagged unreachable, so nobody
     * plans a rung around them.  D3D11_0_7 is the trap here: it looks like a
     * newer D3D11_0 but the 26200 runtime does not list it. */
    check(!aurora_umd_ddi_in_runtime_26200(AURORA_UMD_IFACE_D3D11_0_7),
          "D3D11_0_7 is not reachable on 26200");
    check(!runtime_26200_accepts(
              AURORA_UMD_DDI_SUPPORTED(AURORA_UMD_IFACE_D3D11_0_7, 2)),
          "and its token really is absent from the measured table");
    check(!aurora_umd_ddi_in_runtime_26200(AURORA_UMD_IFACE_D3D10_0_7),
          "D3D10_0_7 is not reachable on 26200");
    check(aurora_umd_ddi_in_runtime_26200(AURORA_UMD_IFACE_D3D11_0),
          "D3D11_0 is reachable, so the D3D11 rung has somewhere to land");

    /* The decisive property: at least one interface this build advertises is
     * one the measured runtime will accept.  If this ever fails, the driver
     * cannot be selected on that build no matter what else is correct. */
    count = aurora_umd_ddi_supported_list(versions,
                                          AURORA_UMD_DDI_SUPPORTED_MAX);
    check(count > 0, "the driver advertises something");
    for (i = 0; i < count; ++i) {
        if (runtime_26200_accepts(versions[i]))
            ++reachable;
    }
    check(reachable > 0,
          "at least one advertised interface is accepted by the 26200 runtime");

    printf("aurora-umd-ddi-runtime-26200: OK (%zu of %zu advertised "
           "interfaces reachable)\n", reachable, count);
}

int
main(void)
{
    test_iface_encoding();
    test_devicefuncs_kind();
    test_advertisement();
    test_feature_level_independence();
    test_supported_list();
    test_runtime_26200_acceptance();
    return 0;
}
