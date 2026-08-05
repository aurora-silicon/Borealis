/* SPDX-License-Identifier: MIT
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
    /* Mode setting belongs to the display adapter (drivers/AppleDisplay), which
     * owns the single fixed 3024x1964 VidPN.  A render-only adapter must not
     * claim it. */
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
AuroraUmdFillDxgiFuncs(DXGI1_1_DDI_BASE_FUNCTIONS *pFuncs)
{
    if (pFuncs == NULL)
        return;

    pFuncs->pfnPresent                 = AuroraDxgiPresent;
    pFuncs->pfnGetGammaCaps            = AuroraDxgiGetGammaCaps;
    pFuncs->pfnSetDisplayMode          = AuroraDxgiSetDisplayMode;
    pFuncs->pfnSetResourcePriority     = AuroraDxgiSetResourcePriority;
    pFuncs->pfnQueryResourceResidency  = AuroraDxgiQueryResourceResidency;
    pFuncs->pfnRotateResourceIdentities = AuroraDxgiRotateResourceIdentities;
    pFuncs->pfnBlt                     = AuroraDxgiBlt;
    pFuncs->pfnResolveSharedResource   = AuroraDxgiResolveSharedResource;
}
