/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Adapter-level DDI: OpenAdapter10 / OpenAdapter10_2 and the adapter function
 * table.  These are the two exported symbols the system d3d11.dll resolves
 * after loading the DLL named by the adapter's UserModeDriverName registry
 * value; everything else in this driver is reached through function pointers
 * handed out here.
 */

#include "aurora_ddi.h"

/* ---------------------------------------------------------------------------
 * Bind the portable version core to the WDK's own macros.
 *
 * aurora_umd_ddi.h mirrors these constants so the negotiation logic can be
 * host-tested without a WDK.  The asserts below are the only thing that keeps
 * the mirror honest: if a future WDK renumbers an interface version, this
 * translation unit stops compiling instead of the driver silently accepting a
 * version it cannot serve.
 * ------------------------------------------------------------------------- */
#define AURORA_ASSERT_IFACE(mirror, wdk) \
    C_ASSERT((UINT32)(mirror) == (UINT32)(wdk))

AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D10_0,   D3D10_0_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D10_0_X, D3D10_0_x_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D10_0_7, D3D10_0_7_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D10_1,   D3D10_1_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D10_1_X, D3D10_1_x_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D10_1_7, D3D10_1_7_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D11_0,   D3D11_0_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D11_0_7, D3D11_0_7_DDI_INTERFACE_VERSION);
AURORA_ASSERT_IFACE(AURORA_UMD_IFACE_D3D11_1,   D3D11_1_DDI_INTERFACE_VERSION);

C_ASSERT((UINT64)AURORA_UMD_DDI_SUPPORTED(D3D11_0_DDI_INTERFACE_VERSION,
                                          D3D11_0_DDI_BUILD_VERSION) ==
         (UINT64)D3D11_0_DDI_SUPPORTED);
C_ASSERT((UINT64)AURORA_UMD_DDI_SUPPORTED(D3D10_0_DDI_INTERFACE_VERSION,
                                          D3D10_0_DDI_BUILD_VERSION) ==
         (UINT64)D3D10_0_DDI_SUPPORTED);
C_ASSERT((UINT32)AURORA_UMD_BUILD_D3D11_0 == (UINT32)D3D11_0_DDI_BUILD_VERSION);

/* The size assertions below are what make "the shape is correct against the
 * WDK headers" a checked claim rather than a description.  The numbers are the
 * ARM64 values MEASURED against WDK 26100.6584 / SDK 26100.6584. */
C_ASSERT(sizeof(D3D11DDI_DEVICEFUNCS) == 1200);
C_ASSERT(sizeof(D3D11DDI_DEVICEFUNCS) / sizeof(void *) == 150);
C_ASSERT(sizeof(D3D10DDI_DEVICEFUNCS) == 808);
C_ASSERT(sizeof(D3D10_1DDI_DEVICEFUNCS) == 824);
C_ASSERT(sizeof(D3D10_2DDI_ADAPTERFUNCS) == 40);
C_ASSERT(sizeof(D3D10DDIARG_OPENADAPTER) == 40);
C_ASSERT(sizeof(D3D10DDIARG_CREATEDEVICE) == 88);
C_ASSERT(sizeof(DXGI1_1_DDI_BASE_FUNCTIONS) == 64);

static HRESULT APIENTRY AuroraCloseAdapter(D3D10DDI_HADAPTER hAdapter);

/* ---------------------------------------------------------------------------
 * pfnGetSupportedVersions
 *
 * Two-call protocol: the runtime first calls with pSupportedDDIInterfaceVersions
 * NULL to learn the count, then again with a buffer.  *puEntries is in/out on
 * the second call -- it carries the caller's capacity in and the true count
 * out.
 * ------------------------------------------------------------------------- */
static HRESULT APIENTRY
AuroraGetSupportedVersions(D3D10DDI_HADAPTER hAdapter,
                           UINT32 *puEntries,
                           UINT64 *pSupportedDDIInterfaceVersions)
{
    UINT64 versions[AURORA_UMD_DDI_SUPPORTED_MAX];
    size_t count;
    size_t i;

    (void)hAdapter;

    AURORA_UMD_DIAG_TRACE("GetSupportedVersions",
                          pSupportedDDIInterfaceVersions != NULL);

    if (puEntries == NULL)
        return E_INVALIDARG;

    count = aurora_umd_ddi_supported_list(versions,
                                          AURORA_UMD_DDI_SUPPORTED_MAX);
    if (count == 0)
        return E_FAIL;

    if (pSupportedDDIInterfaceVersions == NULL) {
        *puEntries = (UINT32)count;
        return S_OK;
    }

    if ((size_t)*puEntries < count) {
        *puEntries = (UINT32)count;
        return E_OUTOFMEMORY;
    }

    for (i = 0; i < count; ++i)
        pSupportedDDIInterfaceVersions[i] = versions[i];

    *puEntries = (UINT32)count;
    return S_OK;
}

/* ---------------------------------------------------------------------------
 * pfnGetCaps
 *
 * Zeroing the caps block is the fail-closed answer: every D3D10_2DDICAPS_*
 * payload is defined so that all-zero means "this optional capability is not
 * present".  Aurora will fill individual caps as the corresponding DDI entries
 * become real; reporting a capability before its entry points exist would make
 * the runtime call a trap.
 *
 * THE SIZE DISCIPLINE, recorded before there is anything to get wrong.
 *
 * pData->DataSize is the RUNTIME'S statement of how large pData->pData is, and
 * it varies with the caps type *and with the runtime version*.  The only safe
 * rule is to write min(what this driver knows for that type, DataSize) and
 * never sizeof() of a struct from the headers this driver happened to compile
 * against -- the runtime may be newer or older than the WDK.
 *
 * This is the same defect class as two already found here: the DXGI DDI table
 * being 7 pointers at DXGI 1.0 and 8 from 1.1 (aurora_dxgi.c), and the sibling
 * miniport's DXGKRNL_INTERFACE possibly not being the version it compiled
 * against.  All three are "a width that looks like a compile-time constant but
 * is a runtime input".
 *
 * Zeroing exactly DataSize is correct today because zero is the right answer
 * for every type and carries no layout assumption.  The moment a real payload
 * is written here it must be bounded by DataSize, which is why the helper
 * below exists now rather than later.
 * ------------------------------------------------------------------------- */

/* Write `len` bytes of `src` into the runtime's caps buffer, clamped to what
 * the runtime says it allocated.  Returns FALSE if the runtime's buffer is too
 * small for the payload, which is a version mismatch the caller must report
 * rather than silently truncate. */
static BOOL
AuroraWriteCaps(CONST D3D10_2DDIARG_GETCAPS *pData, const void *src, SIZE_T len)
{
    if (pData->DataSize < len)
        return FALSE;

    CopyMemory(pData->pData, src, len);
    if (pData->DataSize > len) {
        /* The runtime asked for a newer, wider payload than this driver
         * knows.  Zero the tail so the unknown fields read as "not
         * supported" rather than as uninitialised runtime memory. */
        ZeroMemory((BYTE *)pData->pData + len, pData->DataSize - len);
    }
    return TRUE;
}

static HRESULT APIENTRY
AuroraGetCaps(D3D10DDI_HADAPTER hAdapter, CONST D3D10_2DDIARG_GETCAPS *pData)
{
    (void)hAdapter;
    (void)AuroraWriteCaps;   /* used once a real payload is reported */

    AURORA_UMD_DIAG_TRACE("GetCaps.Type", pData ? (unsigned long)pData->Type
                                                : 0xfffffffful);

    if (pData == NULL || pData->pData == NULL)
        return E_INVALIDARG;
    if (pData->DataSize == 0)
        return E_INVALIDARG;

    /* No optional capability is claimed yet, and all-zero is how the DDI
     * spells that for every type.  Bounded by the runtime's own DataSize --
     * never by a sizeof from these headers. */
    ZeroMemory(pData->pData, pData->DataSize);
    return S_OK;
}

/* ---------------------------------------------------------------------------
 * Adapter identity -- deliberately behind one accessor.
 *
 * Everything this driver assumes about the adapter it is running on goes
 * through here, and nothing else in the tree reads adapter shape directly.
 * The reason is a live architectural question rather than style: the render
 * miniport currently reports zero video-present sources (render-only, with
 * AppleDisplay keeping the panel), but the VSync / present-completion work may
 * reverse that -- either by making the display driver render-capable or by
 * folding the panel into the render adapter.  If it reverses, what a UMD may
 * assume about VidPN ownership, present, and gamma changes with it.
 *
 * Confining that to one function means the reversal edits one place instead of
 * spreading through the resource and present paths.  Same discipline already
 * adopted for GPU virtual addresses (README §2.6), and for the same reason:
 * the answer is not settled, so the code should not spread the assumption.
 *
 * Today the answer is a compile-time constant because there is no adapter to
 * ask -- the miniport's StartDevice returns STATUS_NOT_IMPLEMENTED.  When
 * there is one, this becomes a KMTQAITYPE_UMDRIVERPRIVATE query and nothing
 * above it changes.
 * ------------------------------------------------------------------------- */
BOOL
AuroraUmdAdapterOwnsDisplay(const AuroraAdapter *pAdapter)
{
    (void)pAdapter;

    /* MEASURED intent, not measured behaviour: AppleAgxWddm registers
     * RenderSupported=1, DisplaySupported=0 (CONTRACT.md §1/§2.2), so the
     * render adapter owns no VidPN and must refuse display-side DDIs.
     * aurora_dxgi.c's SetDisplayMode / present refusals are the consequence
     * of this returning FALSE, and would need revisiting if it ever does
     * not. */
    return FALSE;
}

static HRESULT
AuroraOpenAdapterCommon(D3D10DDIARG_OPENADAPTER *pOpenData, BOOL is10_2)
{
    AuroraAdapter *pAdapter;

    if (pOpenData == NULL || pOpenData->pAdapterFuncs == NULL)
        return E_INVALIDARG;

    pAdapter = (AuroraAdapter *)HeapAlloc(GetProcessHeap(),
                                          HEAP_ZERO_MEMORY,
                                          sizeof *pAdapter);
    if (pAdapter == NULL)
        return E_OUTOFMEMORY;

    pAdapter->Signature     = AURORA_ADAPTER_SIGNATURE;
    pAdapter->OpenInterface = pOpenData->Interface;
    pAdapter->hRTAdapter    = pOpenData->hRTAdapter;
    pAdapter->OpenedAs10_2  = is10_2;
    if (pOpenData->pAdapterCallbacks != NULL)
        pAdapter->AdapterCallbacks = *pOpenData->pAdapterCallbacks;

    pOpenData->hAdapter.pDrvPrivate = pAdapter;

    pOpenData->pAdapterFuncs->pfnCalcPrivateDeviceSize =
        AuroraCalcPrivateDeviceSize;
    pOpenData->pAdapterFuncs->pfnCreateDevice  = AuroraCreateDevice;
    pOpenData->pAdapterFuncs->pfnCloseAdapter  = AuroraCloseAdapter;

    return S_OK;
}

/* ---------------------------------------------------------------------------
 * OpenAdapter10
 *
 * The legacy entry point.  Unlike OpenAdapter10_2 it must validate
 * pOpenData->Interface here, because there is no pfnGetSupportedVersions
 * negotiation on this path -- the runtime has already chosen.
 * ------------------------------------------------------------------------- */
HRESULT APIENTRY
OpenAdapter10(D3D10DDIARG_OPENADAPTER *pOpenData)
{
    AURORA_UMD_DIAG_TRACE("OpenAdapter10",
                          pOpenData ? pOpenData->Interface : 0);

    if (pOpenData == NULL)
        return E_INVALIDARG;

    if (!aurora_umd_ddi_iface_accepted(pOpenData->Interface))
        return E_FAIL;

    return AuroraOpenAdapterCommon(pOpenData, FALSE);
}

/* ---------------------------------------------------------------------------
 * OpenAdapter10_2
 *
 * The modern entry point, and the one the D3D11 runtime uses.  Interface is
 * documented as "ignore on OpenAdapter10_2": the runtime negotiates through
 * pfnGetSupportedVersions and then passes the chosen version to CreateDevice.
 * Validating it here would break that negotiation.
 * ------------------------------------------------------------------------- */
HRESULT APIENTRY
OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pOpenData)
{
    HRESULT hr;

    AURORA_UMD_DIAG_TRACE("OpenAdapter10_2",
                          pOpenData ? pOpenData->Interface : 0);

    hr = AuroraOpenAdapterCommon(pOpenData, TRUE);

    if (SUCCEEDED(hr)) {
        pOpenData->pAdapterFuncs_2->pfnGetSupportedVersions =
            AuroraGetSupportedVersions;
        pOpenData->pAdapterFuncs_2->pfnGetCaps = AuroraGetCaps;
    }

    return hr;
}

static HRESULT APIENTRY
AuroraCloseAdapter(D3D10DDI_HADAPTER hAdapter)
{
    AuroraAdapter *pAdapter = AuroraCastAdapter(hAdapter);

    if (pAdapter == NULL || pAdapter->Signature != AURORA_ADAPTER_SIGNATURE)
        return E_INVALIDARG;

    pAdapter->Signature = 0;
    HeapFree(GetProcessHeap(), 0, pAdapter);
    return S_OK;
}
