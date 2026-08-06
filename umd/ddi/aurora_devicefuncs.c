/* SPDX-License-Identifier: MIT
 *
 * The D3D11DDI_DEVICEFUNCS table.
 *
 * Every one of the 150 slots is filled from the generated table in
 * aurora_devicefuncs_gen.inc, which is derived directly from the pinned WDK
 * header (umd/tools/gen-devicefuncs.py).  Entries this driver actually
 * implements are then overwritten below.  Everything still holding a trap
 * after that is genuinely unimplemented and says so at runtime through
 * pfnSetErrorCb; nothing in this file pretends to work.
 */

#include "aurora_ddi.h"

/* Keep the mirrored DXGI_FORMAT values in umd/core/aurora_umd_format.h honest
 * against the SDK.  A renumbering would otherwise turn into wrong format caps
 * and, through the row-pitch maths, wrong allocation sizes. */
C_ASSERT((UINT)AURORA_FMT_R8G8B8A8_UNORM      == (UINT)DXGI_FORMAT_R8G8B8A8_UNORM);
C_ASSERT((UINT)AURORA_FMT_R8G8B8A8_UNORM_SRGB == (UINT)DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
C_ASSERT((UINT)AURORA_FMT_B8G8R8A8_UNORM      == (UINT)DXGI_FORMAT_B8G8R8A8_UNORM);
C_ASSERT((UINT)AURORA_FMT_R32G32B32A32_FLOAT  == (UINT)DXGI_FORMAT_R32G32B32A32_FLOAT);
C_ASSERT((UINT)AURORA_FMT_R16G16B16A16_FLOAT  == (UINT)DXGI_FORMAT_R16G16B16A16_FLOAT);
C_ASSERT((UINT)AURORA_FMT_R10G10B10A2_UNORM   == (UINT)DXGI_FORMAT_R10G10B10A2_UNORM);
C_ASSERT((UINT)AURORA_FMT_D32_FLOAT           == (UINT)DXGI_FORMAT_D32_FLOAT);
C_ASSERT((UINT)AURORA_FMT_D24_UNORM_S8_UINT   == (UINT)DXGI_FORMAT_D24_UNORM_S8_UINT);
C_ASSERT((UINT)AURORA_FMT_D16_UNORM           == (UINT)DXGI_FORMAT_D16_UNORM);
C_ASSERT((UINT)AURORA_FMT_BC1_UNORM           == (UINT)DXGI_FORMAT_BC1_UNORM);
C_ASSERT((UINT)AURORA_FMT_BC5_UNORM           == (UINT)DXGI_FORMAT_BC5_UNORM);
C_ASSERT((UINT)AURORA_FMT_UNKNOWN             == (UINT)DXGI_FORMAT_UNKNOWN);

/* Same for the format-capability bits reported by pfnCheckFormatSupport.
 * These five assertions already earned their place: the first draft of
 * aurora_umd_format.h carried the *public* D3D11_FORMAT_SUPPORT values, which
 * are a different enum entirely, and these asserts is what caught it. */
C_ASSERT((UINT)AURORA_FMTCAP_SHADER_SAMPLE    == (UINT)D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE);
C_ASSERT((UINT)AURORA_FMTCAP_RENDER_TARGET    == (UINT)D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET);
C_ASSERT((UINT)AURORA_FMTCAP_BLENDABLE        == (UINT)D3D10_DDI_FORMAT_SUPPORT_BLENDABLE);
C_ASSERT((UINT)AURORA_FMTCAP_MULTISAMPLE_RT   == (UINT)D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET);
C_ASSERT((UINT)AURORA_FMTCAP_MULTISAMPLE_LOAD == (UINT)D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD);

VOID APIENTRY AuroraUmdDestroyDevice(D3D10DDI_HDEVICE hDevice);

/* Rebuild the runtime handle from our own device pointer, for the few places
 * that need to report through a callback taking the handle rather than the
 * struct. */
static __inline D3D10DDI_HDEVICE
AuroraDeviceHandle(AuroraDevice *pDevice)
{
    D3D10DDI_HDEVICE h;

    h.pDrvPrivate = pDevice;
    return h;
}

#include "aurora_devicefuncs_gen.inc"

/* Each generated table must be exactly as wide as the header's struct.  If a
 * future WDK adds a slot, this fires instead of leaving the new slot NULL. */
C_ASSERT(AURORA_UMD_DEVICEFUNCS10_ENTRY_COUNT ==
         sizeof(D3D10DDI_DEVICEFUNCS) / sizeof(void *));
C_ASSERT(AURORA_UMD_DEVICEFUNCS11_ENTRY_COUNT ==
         sizeof(D3D11DDI_DEVICEFUNCS) / sizeof(void *));

/* ---------------------------------------------------------------------------
 * Implemented entries
 * ------------------------------------------------------------------------- */

/* The runtime may relocate the function table (it does so when transitioning
 * a device between the immediate and a deferred context representation).  The
 * driver must re-publish into the new storage; failing to implement this is a
 * use-after-free of the old table, so it is implemented from the start even
 * though nothing else in the device is.
 *
 * There is one of these per table width, and they are NOT interchangeable:
 * PFND3D10DDI_RELOCATEDEVICEFUNCS takes D3D10DDI_DEVICEFUNCS*
 * (d3d10umddi.h:1489-1490) while PFND3D11DDI_RELOCATEDEVICEFUNCS takes
 * D3D11DDI_DEVICEFUNCS* (:2289-2290).  Installing the wrong one would refill
 * 150 slots into a 101-slot allocation. */
static VOID APIENTRY
AuroraRelocateDeviceFuncs10(D3D10DDI_HDEVICE hDevice,
                            D3D10DDI_DEVICEFUNCS *pFuncs)
{
    AuroraDevice *pDevice = AuroraCastDevice(hDevice);

    if (pDevice == NULL || pDevice->Signature != AURORA_DEVICE_SIGNATURE ||
        pFuncs == NULL)
        return;

    AuroraUmdFillDeviceFuncs10(pDevice, pFuncs);
}

static VOID APIENTRY
AuroraRelocateDeviceFuncs11(D3D10DDI_HDEVICE hDevice,
                            D3D11DDI_DEVICEFUNCS *pFuncs)
{
    AuroraDevice *pDevice = AuroraCastDevice(hDevice);

    if (pDevice == NULL || pDevice->Signature != AURORA_DEVICE_SIGNATURE ||
        pFuncs == NULL)
        return;

    AuroraUmdFillDeviceFuncs11(pDevice, pFuncs);
}

static VOID APIENTRY
AuroraCheckFormatSupport(D3D10DDI_HDEVICE hDevice,
                         DXGI_FORMAT Format,
                         UINT *pFormatCaps)
{
    (void)hDevice;

    if (pFormatCaps == NULL)
        return;

    *pFormatCaps = aurora_umd_format_caps((uint32_t)Format);
}

/* One quality level at sample count 1 is the only honest answer while the
 * render backend does not exist: reporting zero would make the runtime believe
 * even single-sampled rendering is unavailable, and reporting more would
 * advertise MSAA that nothing implements. */
static VOID APIENTRY
AuroraCheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice,
                                    DXGI_FORMAT Format,
                                    UINT SampleCount,
                                    UINT *pNumQualityLevels)
{
    (void)hDevice;

    if (pNumQualityLevels == NULL)
        return;

    if (SampleCount == 1u && aurora_umd_format_caps((uint32_t)Format) != 0u)
        *pNumQualityLevels = 1u;
    else
        *pNumQualityLevels = 0u;
}

static VOID APIENTRY
AuroraCheckCounterInfo(D3D10DDI_HDEVICE hDevice,
                       D3D10DDI_COUNTER_INFO *pInfo)
{
    (void)hDevice;

    if (pInfo == NULL)
        return;

    /* No device-dependent counters.  All-zero is the defined "none" answer. */
    ZeroMemory(pInfo, sizeof *pInfo);
}

static VOID APIENTRY
AuroraCheckCounter(D3D10DDI_HDEVICE hDevice,
                   D3D10DDI_QUERY Query,
                   D3D10DDI_COUNTER_TYPE *pCounterType,
                   UINT *pActiveCounters,
                   LPSTR pName, UINT *pNameLength,
                   LPSTR pUnits, UINT *pUnitsLength,
                   LPSTR pDescription, UINT *pDescriptionLength)
{
    (void)Query;
    (void)pName;
    (void)pUnits;
    (void)pDescription;

    if (pCounterType != NULL)
        *pCounterType = D3D10DDI_COUNTER_TYPE_UINT32;
    if (pActiveCounters != NULL)
        *pActiveCounters = 0u;
    if (pNameLength != NULL)
        *pNameLength = 0u;
    if (pUnitsLength != NULL)
        *pUnitsLength = 0u;
    if (pDescriptionLength != NULL)
        *pDescriptionLength = 0u;

    /* CheckCounter has no return value; the DDI reports "unsupported" through
     * the error callback. */
    AuroraUmdReportError(hDevice, DXGI_DDI_ERR_UNSUPPORTED);
}

/* Legacy D3D10 text-filter hint.  A no-op is a complete implementation: there
 * is no state to keep when the driver does not implement the ClearType filter
 * path, and the DDI defines no failure for it. */
static VOID APIENTRY
AuroraSetTextFilterSize(D3D10DDI_HDEVICE hDevice, UINT Width, UINT Height)
{
    (void)hDevice;
    (void)Width;
    (void)Height;
}

/* The seven entries below are the ones whose *correct* implementation does not
 * depend on a backend, so they are the same in both tables.  The macro keeps
 * the two fill functions from drifting apart, which matters because a slot
 * implemented in one table and trapped in the other would behave differently
 * depending only on which DDI version the runtime happened to negotiate.
 *
 * Everything else -- every draw, dispatch, resource, view, shader, query and
 * map entry point -- stays a trap until the WDDM render miniport lands and the
 * backend can allocate and submit.  See umd/README.md. */
#define AURORA_UMD_FILL_BACKEND_FREE_ENTRIES(pFuncs)                    \
    do {                                                                \
        (pFuncs)->pfnDestroyDevice = AuroraUmdDestroyDevice;            \
        (pFuncs)->pfnCheckFormatSupport = AuroraCheckFormatSupport;     \
        (pFuncs)->pfnCheckMultisampleQualityLevels =                    \
            AuroraCheckMultisampleQualityLevels;                        \
        (pFuncs)->pfnCheckCounterInfo = AuroraCheckCounterInfo;         \
        (pFuncs)->pfnCheckCounter = AuroraCheckCounter;                 \
        (pFuncs)->pfnSetTextFilterSize = AuroraSetTextFilterSize;       \
    } while (0)

VOID
AuroraUmdFillDeviceFuncs10(AuroraDevice *pDevice, D3D10DDI_DEVICEFUNCS *pFuncs)
{
    if (pDevice == NULL || pFuncs == NULL)
        return;

    /* Trap-fill first so no slot can be left NULL by an omission below. */
    AuroraUmdFillDeviceFuncTraps10(pFuncs);

    AURORA_UMD_FILL_BACKEND_FREE_ENTRIES(pFuncs);
    pFuncs->pfnRelocateDeviceFuncs = AuroraRelocateDeviceFuncs10;

    /* Checked here, not trusted to review: a silent destructor is correct only
     * while its constructor is also a stub.  See AuroraUmdTrapDestroyVoid. */
    if (!AuroraUmdCheckDestroyPairing10(pFuncs))
        AuroraUmdReportError(AuroraDeviceHandle(pDevice), E_UNEXPECTED);
}

VOID
AuroraUmdFillDeviceFuncs11(AuroraDevice *pDevice, D3D11DDI_DEVICEFUNCS *pFuncs)
{
    if (pDevice == NULL || pFuncs == NULL)
        return;

    AuroraUmdFillDeviceFuncTraps11(pFuncs);

    AURORA_UMD_FILL_BACKEND_FREE_ENTRIES(pFuncs);
    pFuncs->pfnRelocateDeviceFuncs = AuroraRelocateDeviceFuncs11;

    if (!AuroraUmdCheckDestroyPairing11(pFuncs))
        AuroraUmdReportError(AuroraDeviceHandle(pDevice), E_UNEXPECTED);
}
