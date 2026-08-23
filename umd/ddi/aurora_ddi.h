/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Internal definitions for the Aurora D3D11 user-mode display driver.
 *
 * Build contract (see umd/README.md):
 *   WDK  26100.6584  Include/10.0.26100.0/um/d3d10umddi.h
 *   SDK  26100.6584  Include/10.0.26100.0/{shared,um}
 *   toolchain llvm-mingw 20260616 aarch64-w64-mingw32-clang
 *
 * ARM64 only.  Several constructs here rely on AAPCS64 argument passing (see
 * aurora_trap.c) and would be wrong under a callee-cleanup convention.
 */

#ifndef AURORA_DDI_H
#define AURORA_DDI_H

#if !defined(_M_ARM64) && !defined(__aarch64__)
#error "The Aurora UMD is ARM64-only; see aurora_trap.c for why."
#endif

#include <windows.h>

/* d3d10_1.h before d3d10umddi.h: the WDK header declares the D3D10.x limit
 * constants as `const` globals rather than macros, which multiply-defines them
 * at link time unless the public header is included first.  Mesa's
 * src/gallium/frontends/d3d10umd/DriverIncludes.h:41-45 documents the same
 * workaround; this is not an Aurora-specific quirk. */
#include <d3d10_1.h>

#define D3D10DDI_MINOR_HEADER_VERSION 2
#define D3D11DDI_MINOR_HEADER_VERSION 3
#include <d3d10umddi.h>

#include "aurora_umd_ddi.h"
#include "aurora_umd_format.h"
#include "aurora_umd_objsize.h"

/* ---------------------------------------------------------------------------
 * Diagnostic trace hook -- compiled in ONLY for AuroraD3D11_diag.dll, the
 * Stage B instrumentation variant (umd/probe/aurora_kmt_diag.c provides the
 * implementation).  The shipping build does not define AURORA_UMD_DIAG, the
 * macro erases to a no-op, and the audited export surface and behaviour of
 * AuroraD3D11.dll are untouched -- build-macos.sh enforces the export half.
 * ------------------------------------------------------------------------- */
#ifdef AURORA_UMD_DIAG
void AuroraUmdDiagRecord(const char *what, unsigned long value);
#define AURORA_UMD_DIAG_TRACE(what, value) \
    AuroraUmdDiagRecord((what), (unsigned long)(value))
#else
#define AURORA_UMD_DIAG_TRACE(what, value) ((void)0)
#endif

/* ---------------------------------------------------------------------------
 * Adapter and device objects
 *
 * The runtime owns the storage for the device: it asks pfnCalcPrivateDeviceSize
 * how many bytes to reserve, allocates them, and passes the block back as
 * D3D10DDIARG_CREATEDEVICE::hDrvDevice.  The driver must construct in place and
 * must not free it.  The adapter, by contrast, is driver-allocated and freed in
 * pfnCloseAdapter.
 * ------------------------------------------------------------------------- */

typedef struct AuroraAdapter {
    UINT32                          Signature;
    UINT32                          OpenInterface;   /* as passed to OpenAdapter */
    D3D10DDI_HRTADAPTER             hRTAdapter;
    D3DDDI_ADAPTERCALLBACKS         AdapterCallbacks;
    BOOL                            OpenedAs10_2;
} AuroraAdapter;

typedef struct AuroraDevice {
    UINT32                              Signature;
    UINT32                              Interface;   /* negotiated DDI version */
    enum aurora_umd_devicefuncs_kind    FuncsKind;
    enum aurora_umd_feature_level       FeatureLevel;

    AuroraAdapter                      *pAdapter;

    /* Runtime handles and callbacks.  These are the only route back into the
     * runtime; in particular pfnSetErrorCb is how a VOID-returning DDI entry
     * reports failure, and the trap layer depends on it. */
    D3D10DDI_HRTCORELAYER               hRTCoreLayer;
    D3D10DDI_HRTDEVICE                  hRTDevice;
    D3DDDI_DEVICECALLBACKS              KTCallbacks;
    D3D10DDI_CORELAYER_DEVICECALLBACKS  UMCallbacks;
    DXGI_DDI_BASE_CALLBACKS            *pDXGIBaseCallbacks;

    /* Set once the device has reported an unimplemented DDI entry.  Kept so a
     * post-mortem can distinguish "driver refused" from "driver crashed". */
    LONG                                UnimplementedHits;
} AuroraDevice;

#define AURORA_ADAPTER_SIGNATURE 0x41415841u /* 'AAXA' */
#define AURORA_DEVICE_SIGNATURE  0x44415841u /* 'DAXA' */

static __inline AuroraAdapter *
AuroraCastAdapter(D3D10DDI_HADAPTER hAdapter)
{
    return (AuroraAdapter *)hAdapter.pDrvPrivate;
}

static __inline AuroraDevice *
AuroraCastDevice(D3D10DDI_HDEVICE hDevice)
{
    return (AuroraDevice *)hDevice.pDrvPrivate;
}

/* aurora_trap.c */
VOID    APIENTRY AuroraUmdTrapVoid(D3D10DDI_HDEVICE hDevice);
/* Silent no-op for unimplemented destructors -- see the definition for why a
 * refusal is wrong there specifically. */
VOID    APIENTRY AuroraUmdTrapDestroyVoid(D3D10DDI_HDEVICE hDevice);
HRESULT APIENTRY AuroraUmdTrapHresult(D3D10DDI_HDEVICE hDevice);
SIZE_T  APIENTRY AuroraUmdTrapSizeT(D3D10DDI_HDEVICE hDevice);
BOOL    APIENTRY AuroraUmdTrapBool(D3D10DDI_HDEVICE hDevice);
UINT    APIENTRY AuroraUmdTrapUint(D3D10DDI_HDEVICE hDevice);

/* Report `hr` to the runtime for the current device, if the device handle is
 * one this driver produced.  Safe to call with a handle the trap layer has not
 * validated. */
VOID AuroraUmdReportError(D3D10DDI_HDEVICE hDevice, HRESULT hr);

/* aurora_adapter.c.  The single place adapter shape is decided; see the
 * comment on the definition for why it is confined to one accessor. */
BOOL AuroraUmdAdapterOwnsDisplay(const AuroraAdapter *pAdapter);

/* aurora_devicefuncs.c -- one per table width.  Which one CreateDevice calls
 * is decided by the negotiated interface version, via the host-tested core. */
VOID AuroraUmdFillDeviceFuncs10(AuroraDevice *pDevice,
                                D3D10DDI_DEVICEFUNCS *pFuncs);
VOID AuroraUmdFillDeviceFuncs11(AuroraDevice *pDevice,
                                D3D11DDI_DEVICEFUNCS *pFuncs);

/* aurora_dxgi.c.  Takes the negotiated table kind because the DXGI DDI table
 * is version-widened too: 7 pointers at DXGI 1.0, 8 from DXGI 1.1. */
VOID AuroraUmdFillDxgiFuncs(enum aurora_umd_devicefuncs_kind kind,
                            DXGI_DDI_BASE_ARGS *pArgs);

/* aurora_device.c */
SIZE_T APIENTRY AuroraCalcPrivateDeviceSize(
    D3D10DDI_HADAPTER hAdapter,
    CONST D3D10DDIARG_CALCPRIVATEDEVICESIZE *pData);

HRESULT APIENTRY AuroraCreateDevice(D3D10DDI_HADAPTER hAdapter,
                                    D3D10DDIARG_CREATEDEVICE *pCreateData);

#endif /* AURORA_DDI_H */
