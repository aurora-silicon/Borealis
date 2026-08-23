/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Portable DDI interface-version negotiation for the Aurora D3D11 UMD.
 *
 * This file deliberately has no Windows dependency so the negotiation logic
 * can be host-tested on macOS.  Every constant mirrors a macro in the pinned
 * WDK header and is re-checked against that macro by a _Static_assert in
 * umd/ddi/aurora_adapter.c -- the same mirror-and-assert discipline used by
 * drivers/AppleAgxGpu/cores/kmd-uapi-core/kmd_uapi.h for the Mesa UAPI.
 *
 * Source of every value below:
 *   WDK 26100.6584 Include/10.0.26100.0/um/d3d10umddi.h
 *     :7685  D3D10_DDI_MAJOR_VERSION 10
 *     :7686  D3D10_0_DDI_MINOR_VERSION 1     / :7688 BUILD 4
 *     :7696  D3D10_1_DDI_MINOR_VERSION 2     / :7698 BUILD 1
 *     :7702  D3D11_DDI_MAJOR_VERSION 11
 *     :7703  D3D11_0_DDI_MINOR_VERSION 10    / :7705 BUILD 2
 *     :7723  D3D10_0_x_DDI_MINOR_VERSION 6
 *     :7735  D3D10_1_x_DDI_MINOR_VERSION 7
 *     :7747  D3D10_0_7_DDI_MINOR_VERSION 9
 *     :7753  D3D10_1_7_DDI_MINOR_VERSION 10
 *     :7764  D3D11_0_7_DDI_MINOR_VERSION 11  / :7766 BUILD 2
 *     :7786  D3D11_1_DDI_MINOR_VERSION 15    / :7788 BUILD 0
 *   and the shared encoding
 *     IFACE     = (major << 16) | minor
 *     SUPPORTED = ((u64)IFACE << 32) | ((u64)BUILD << 16)
 */

#ifndef AURORA_UMD_DDI_H
#define AURORA_UMD_DDI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AURORA_UMD_DDI_MAJOR_10 10u
#define AURORA_UMD_DDI_MAJOR_11 11u

#define AURORA_UMD_DDI_IFACE(major, minor) \
    (((uint32_t)(major) << 16) | (uint32_t)(minor))

#define AURORA_UMD_DDI_SUPPORTED(iface, build) \
    ((((uint64_t)(uint32_t)(iface)) << 32) | (((uint64_t)(uint32_t)(build)) << 16))

/* Interface versions the runtime may present to OpenAdapter/CreateDevice. */
enum {
    AURORA_UMD_IFACE_D3D10_0        = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_10, 1),
    AURORA_UMD_IFACE_D3D10_1        = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_10, 2),
    AURORA_UMD_IFACE_D3D10_0_X      = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_10, 6),
    AURORA_UMD_IFACE_D3D10_1_X      = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_10, 7),
    AURORA_UMD_IFACE_D3D10_0_7      = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_10, 9),
    AURORA_UMD_IFACE_D3D10_1_7      = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_10, 10),
    AURORA_UMD_IFACE_D3D11_0        = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_11, 10),
    AURORA_UMD_IFACE_D3D11_0_7      = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_11, 11),
    AURORA_UMD_IFACE_D3D11_1        = AURORA_UMD_DDI_IFACE(AURORA_UMD_DDI_MAJOR_11, 15)
};

enum { AURORA_UMD_BUILD_D3D11_0 = 2u };

/* Which runtime-owned function table CreateDevice must populate.  This is the
 * single most consequential decision the UMD makes: the three tables are
 * different widths (MEASURED, ARM64, WDK 26100.6584: D3D10 808 B / 101 slots,
 * D3D10_1 824 B / 103 slots, D3D11 1200 B / 150 slots) and writing the wrong
 * one past the runtime's allocation is a memory-corruption bug, not a caps
 * bug.  Getting this wrong is why it is host-tested. */
enum aurora_umd_devicefuncs_kind {
    AURORA_UMD_DEVICEFUNCS_NONE = 0, /* interface not accepted */
    AURORA_UMD_DEVICEFUNCS_D3D10,
    AURORA_UMD_DEVICEFUNCS_D3D10_1,
    AURORA_UMD_DEVICEFUNCS_D3D11
};

/* Highest D3D feature level this UMD may report for a given interface.
 * Encoded as the public D3D_FEATURE_LEVEL numeric values. */
enum aurora_umd_feature_level {
    AURORA_UMD_FL_NONE  = 0x0000,
    AURORA_UMD_FL_9_1   = 0x9100,
    AURORA_UMD_FL_9_3   = 0x9300,
    AURORA_UMD_FL_10_0  = 0xa000,
    AURORA_UMD_FL_10_1  = 0xa100,
    AURORA_UMD_FL_11_0  = 0xb000
};

/* DDI interface version and feature level are INDEPENDENT, and conflating them
 * is a real and easy mistake.  The interface version chooses the *width of the
 * function table*; the feature level is a separate promise about what the
 * hardware behind it can do.  A D3D11-DDI driver reporting feature level 10_0
 * is the completely ordinary case -- it is how every D3D11 driver for D3D10
 * hardware works.  So:
 *
 *   - AURORA_UMD_DDI_ADVERTISE_D3D11 controls which interfaces appear in
 *     pfnGetSupportedVersions, i.e. which table this build can fill; and
 *   - AURORA_UMD_MAX_FEATURE_LEVEL clamps what is reported about capability.
 *
 * Only the first can corrupt memory if it is wrong.
 */

/* Which DDI generations this build offers.  The roadmap is D3D10 first, then
 * D3D11, then D3D12, so the defaults track what the planned backend -- Mesa's
 * src/gallium/frontends/d3d10umd -- can actually serve today:
 *
 *   D3D10.0  ON   d3d10umd implements exactly this
 *   D3D10.1  off  d3d10umd has the code but compiles it out
 *                 (State.h:39 SUPPORT_D3D10_1 0); switching it on is a Mesa
 *                 change, so Aurora must not advertise ahead of it
 *   D3D11    off  d3d10umd never fills D3D11DDI_DEVICEFUNCS at all
 *                 (Device.cpp:112-126 has no D3D11 case); the 150-slot table
 *                 is generated and compiled here, but advertising it before
 *                 the entries are real would hand the runtime a table of traps
 *
 * Both tables are generated and both fill paths are compiled in every build,
 * so raising a rung is a one-line change plus the work behind it -- not a new
 * body of code. Interfaces that are recognised but not advertised are refused
 * cleanly rather than falling through to a default.
 */
#ifndef AURORA_UMD_DDI_ADVERTISE_D3D10
#define AURORA_UMD_DDI_ADVERTISE_D3D10 1
#endif
#ifndef AURORA_UMD_DDI_ADVERTISE_D3D10_1
#define AURORA_UMD_DDI_ADVERTISE_D3D10_1 0
#endif
#ifndef AURORA_UMD_DDI_ADVERTISE_D3D11
#define AURORA_UMD_DDI_ADVERTISE_D3D11 0
#endif

/* Milestone gate.  The staged plan in umd/README.md raises feature levels one
 * rung at a time; the driver must never report a rung it cannot serve, because
 * the runtime treats a reported feature level as a promise and does no further
 * probing for core features.  Raising this constant is the single edit that
 * opens a rung, and the host tests pin its effect. */
#ifndef AURORA_UMD_MAX_FEATURE_LEVEL
#define AURORA_UMD_MAX_FEATURE_LEVEL AURORA_UMD_FL_10_0
#endif

/* True if `iface` is an interface version this build advertises and will
 * serve.  Interfaces that are recognised but not advertised return false. */
bool aurora_umd_ddi_iface_accepted(uint32_t iface);

/* Table width the runtime has allocated for `iface`.  This answers the
 * question independently of whether the interface is advertised, because
 * CreateDevice must be able to tell "known but not offered" from "unknown". */
enum aurora_umd_devicefuncs_kind
aurora_umd_ddi_devicefuncs_kind(uint32_t iface);

/* Highest feature level reportable for `iface`, clamped by
 * AURORA_UMD_MAX_FEATURE_LEVEL.  AURORA_UMD_FL_NONE if not accepted. */
enum aurora_umd_feature_level
aurora_umd_ddi_feature_level(uint32_t iface);

/* Capacity needed by aurora_umd_ddi_supported_list(). */
#define AURORA_UMD_DDI_SUPPORTED_MAX 9u

/* Fill `out` with the UINT64 SUPPORTED tokens for every accepted interface,
 * newest first, as pfnGetSupportedVersions must report them.  Returns the
 * number written, or 0 if `cap` is too small (fail closed -- a truncated list
 * would silently drop the newest interface). */
size_t aurora_umd_ddi_supported_list(uint64_t *out, size_t cap);

/* True if `iface` appears in the DDI acceptance table MEASURED inside
 * Microsoft's ARM64 d3d11.dll for Windows 11 25H2 (build 26200).  Advertising
 * a token the runtime does not list is harmless but can never be selected;
 * this is how the host tests check that an advertised rung is actually
 * reachable on the target build. */
bool aurora_umd_ddi_in_runtime_26200(uint32_t iface);

/* Number of interfaces this build advertises. */
size_t aurora_umd_ddi_advertised_count(void);

/* Decompose a SUPPORTED token. */
uint32_t aurora_umd_ddi_supported_iface(uint64_t supported);
uint32_t aurora_umd_ddi_supported_build(uint64_t supported);

#ifdef __cplusplus
}
#endif

#endif /* AURORA_UMD_DDI_H */
