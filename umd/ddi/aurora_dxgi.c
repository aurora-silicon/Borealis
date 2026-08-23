/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * The DXGI DDI base-function table.
 *
 * This is the surface DXGI (not D3D11) drives directly: present, blt, residency
 * and display-mode control.  It is a separate table from D3D11DDI_DEVICEFUNCS
 * and the runtime allocates it separately, handed to CreateDevice through
 * D3D10DDIARG_CREATEDEVICE::DXGIBaseDDI.
 *
 * Unlike the device table these entries all return HRESULT, so an
 * unimplemented one can refuse honestly without needing the error callback.
 * They are written out individually rather than trap-filled because there are
 * only eight of them and each has a distinct correct refusal.
 */

#include "aurora_ddi.h"

/* The DXGI DDI table is version-widened just like the device table, and the
 * runtime sizes its allocation for the version it negotiated.  MEASURED on
 * ARM64 against SDK 26100.6584:
 *
 *   DXGI_DDI_BASE_FUNCTIONS       56 B /  7 pointers   (DXGI 1.0)
 *   DXGI1_1_DDI_BASE_FUNCTIONS    64 B /  8 pointers   (+pfnResolveSharedResource)
 *   DXGI1_2_DDI_BASE_FUNCTIONS   120 B / 15 pointers
 *
 * So a D3D10.0 device gets a SEVEN-entry allocation, and writing the eighth
 * would run one pointer past it.  Mesa's d3d10umd fills exactly the seven base
 * entries and never touches pfnResolveSharedResource
 * (src/gallium/frontends/d3d10umd/Device.cpp, the DXGIBaseDDI block) --
 * corroborating that the base table is what a D3D10.0 device is handed.
 */
C_ASSERT(sizeof(DXGI_DDI_BASE_FUNCTIONS) / sizeof(void *) == 7);
C_ASSERT(sizeof(DXGI1_1_DDI_BASE_FUNCTIONS) / sizeof(void *) == 8);

/* Present is where the whole KMD dependency becomes concrete.  A real present
 * hands the source allocation to dxgkrnl through the runtime's present
 * callback, which routes to the miniport's DxgkDdiPresent.  With no render
 * miniport there is no allocation handle to present and no queue to submit it
 * on, so refusing is the only correct behaviour -- DXGI surfaces this to the
 * application as a failed Present rather than a black or stale window. */
static HRESULT __stdcall
AuroraDxgiPresent(DXGI_DDI_ARG_PRESENT *pArgs)
{
    (void)pArgs;
    return DXGI_DDI_ERR_UNSUPPORTED;
}

static HRESULT __stdcall
AuroraDxgiGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *pArgs)
{
    if (pArgs == NULL || pArgs->pGammaCapabilities == NULL)
        return E_INVALIDARG;

    /* No hardware gamma ramp is programmable from this driver: the panel is
     * owned by the AppleDisplay KMDOD, not by the render adapter.  All-zero
     * capabilities is the defined "not supported" answer. */
    ZeroMemory(pArgs->pGammaCapabilities, sizeof *pArgs->pGammaCapabilities);
    return S_OK;
}

static HRESULT __stdcall
AuroraDxgiSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *pArgs)
{
    (void)pArgs;
    /* Mode setting belongs to whichever adapter owns the VidPN.  Today that is
     * drivers/AppleDisplay and not this one -- see AuroraUmdAdapterOwnsDisplay
     * in aurora_adapter.c, which is the single place that assumption lives. */
    return DXGI_DDI_ERR_UNSUPPORTED;
}

static HRESULT __stdcall
AuroraDxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *pArgs)
{
    (void)pArgs;
    /* Priority is a hint; accepting and ignoring it is legal and avoids
     * failing an application that merely sets an eviction priority. */
    return S_OK;
}

static HRESULT __stdcall
AuroraDxgiQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *pArgs)
{
    (void)pArgs;
    /* Residency is a property of dxgkrnl's video memory manager.  Without a
     * miniport there is no residency to report, and inventing "resident" would
     * let an application skip a make-resident it actually needs. */
    return DXGI_DDI_ERR_UNSUPPORTED;
}

static HRESULT __stdcall
AuroraDxgiRotateResourceIdentities(
    DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *pArgs)
{
    (void)pArgs;
    return DXGI_DDI_ERR_UNSUPPORTED;
}

static HRESULT __stdcall
AuroraDxgiBlt(DXGI_DDI_ARG_BLT *pArgs)
{
    (void)pArgs;
    return DXGI_DDI_ERR_UNSUPPORTED;
}

static HRESULT __stdcall
AuroraDxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *pArgs)
{
    (void)pArgs;
    return DXGI_DDI_ERR_UNSUPPORTED;
}

VOID
AuroraUmdFillDxgiFuncs(enum aurora_umd_devicefuncs_kind kind,
                       DXGI_DDI_BASE_ARGS *pArgs)
{
    DXGI_DDI_BASE_FUNCTIONS *pBase;

    if (pArgs == NULL || pArgs->pDXGIDDIBaseFunctions == NULL)
        return;

    /* The union arms alias one pointer; the *width behind it* is what differs.
     * Fill the seven the base table has, then extend only where the negotiated
     * version guarantees the runtime allocated more. */
    pBase = pArgs->pDXGIDDIBaseFunctions;

    pBase->pfnPresent                  = AuroraDxgiPresent;
    pBase->pfnGetGammaCaps             = AuroraDxgiGetGammaCaps;
    pBase->pfnSetDisplayMode           = AuroraDxgiSetDisplayMode;
    pBase->pfnSetResourcePriority      = AuroraDxgiSetResourcePriority;
    pBase->pfnQueryResourceResidency   = AuroraDxgiQueryResourceResidency;
    pBase->pfnRotateResourceIdentities = AuroraDxgiRotateResourceIdentities;
    pBase->pfnBlt                      = AuroraDxgiBlt;

    /* pfnResolveSharedResource exists only from DXGI 1.1, which the runtime
     * pairs with the D3D10.1 and D3D11 DDIs.  On a D3D10.0 device that slot is
     * one pointer past the end of the runtime's allocation. */
    if (kind == AURORA_UMD_DEVICEFUNCS_D3D10_1 ||
        kind == AURORA_UMD_DEVICEFUNCS_D3D11) {
        pArgs->pDXGIDDIBaseFunctions2->pfnResolveSharedResource =
            AuroraDxgiResolveSharedResource;
    }
}
