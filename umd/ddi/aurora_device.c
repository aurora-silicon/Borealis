/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Device-level DDI: pfnCalcPrivateDeviceSize and pfnCreateDevice.
 *
 * CreateDevice is the hinge of the whole driver.  It receives the interface
 * version the runtime negotiated, and must populate exactly the function table
 * that version implies -- D3D10DDI_DEVICEFUNCS (101 slots), D3D10_1DDI_DEVICEFUNCS
 * (103) or D3D11DDI_DEVICEFUNCS (150).  Those tables live in runtime-owned
 * memory sized for the negotiated version, so writing the wrong one overruns
 * the runtime's allocation.  The choice is made by the host-tested core in
 * umd/core/aurora_umd_ddi.c, not open-coded here.
 */

#include "aurora_ddi.h"

static VOID APIENTRY AuroraDestroyDevice(D3D10DDI_HDEVICE hDevice);

SIZE_T APIENTRY
AuroraCalcPrivateDeviceSize(D3D10DDI_HADAPTER hAdapter,
                            CONST D3D10DDIARG_CALCPRIVATEDEVICESIZE *pData)
{
    uint64_t size;

    (void)hAdapter;
    (void)pData;

    AURORA_UMD_DIAG_TRACE("CalcPrivateDeviceSize.Interface",
                          pData ? pData->Interface : 0);

    size = aurora_umd_size_align(sizeof(AuroraDevice));
    if (size == AURORA_UMD_SIZE_INVALID) {
        /* Unreachable for a fixed-size struct, but the DDI has no error
         * channel here, so the arithmetic is still checked rather than
         * assumed.  Returning 0 would make the runtime hand back a
         * zero-length block that CreateDevice writes through. */
        return sizeof(AuroraDevice);
    }

    return (SIZE_T)size;
}

HRESULT APIENTRY
AuroraCreateDevice(D3D10DDI_HADAPTER hAdapter,
                   D3D10DDIARG_CREATEDEVICE *pCreateData)
{
    AuroraAdapter *pAdapter = AuroraCastAdapter(hAdapter);
    AuroraDevice  *pDevice;
    enum aurora_umd_devicefuncs_kind kind;

    AURORA_UMD_DIAG_TRACE("CreateDevice.Interface",
                          pCreateData ? pCreateData->Interface : 0);

    if (pAdapter == NULL || pAdapter->Signature != AURORA_ADAPTER_SIGNATURE)
        return E_INVALIDARG;
    if (pCreateData == NULL || pCreateData->hDrvDevice.pDrvPrivate == NULL)
        return E_INVALIDARG;

    /* Two separate refusals, because they mean different things.  An interface
     * this build did not advertise means the runtime offered something
     * GetSupportedVersions never listed; an unrecognised interface means the
     * WDK moved under us.  Either way the table width is unknown and filling
     * it would write past the runtime's allocation. */
    if (!aurora_umd_ddi_iface_accepted(pCreateData->Interface))
        return E_FAIL;

    kind = aurora_umd_ddi_devicefuncs_kind(pCreateData->Interface);

    if (pCreateData->pDeviceFuncs == NULL ||
        pCreateData->pKTCallbacks == NULL ||
        pCreateData->pUMCallbacks == NULL)
        return E_INVALIDARG;

    pDevice = AuroraCastDevice(pCreateData->hDrvDevice);
    ZeroMemory(pDevice, sizeof *pDevice);

    pDevice->Signature    = AURORA_DEVICE_SIGNATURE;
    pDevice->Interface    = pCreateData->Interface;
    pDevice->FuncsKind    = kind;
    pDevice->FeatureLevel = aurora_umd_ddi_feature_level(pCreateData->Interface);
    pDevice->pAdapter     = pAdapter;
    pDevice->hRTCoreLayer = pCreateData->hRTCoreLayer;
    pDevice->hRTDevice    = pCreateData->hRTDevice;
    pDevice->KTCallbacks  = *pCreateData->pKTCallbacks;
    pDevice->UMCallbacks  = *pCreateData->pUMCallbacks;
    pDevice->pDXGIBaseCallbacks = pCreateData->DXGIBaseDDI.pDXGIBaseCallbacks;

    /* D3D10DDIARG_CREATEDEVICE's function-table member is a union
     * (d3d10umddi.h:7123-7152), each arm annotated "(Use when Interface ==
     * X_DDI_INTERFACE_VERSION)".  The runtime sized that allocation for the
     * interface it negotiated, so the arm is chosen from the *negotiated
     * version* and nothing else -- 101 slots for D3D10, 150 for D3D11.  Any
     * other basis for the choice writes past the runtime's allocation. */
    switch (kind) {
    case AURORA_UMD_DEVICEFUNCS_D3D10:
        AuroraUmdFillDeviceFuncs10(pDevice, pCreateData->pDeviceFuncs);
        break;
    case AURORA_UMD_DEVICEFUNCS_D3D11:
        AuroraUmdFillDeviceFuncs11(pDevice, pCreateData->p11DeviceFuncs);
        break;
    case AURORA_UMD_DEVICEFUNCS_D3D10_1:
        /* Reachable only if AURORA_UMD_DDI_ADVERTISE_D3D10_1 is switched on
         * before AuroraUmdFillDeviceFuncs10_1 exists.  Refuse rather than fill
         * a 103-slot table with the 101-slot filler. */
    case AURORA_UMD_DEVICEFUNCS_NONE:
    default:
        pDevice->Signature = 0;
        return E_FAIL;
    }

    AuroraUmdFillDxgiFuncs(kind, &pCreateData->DXGIBaseDDI);

    /* pfnDestroyDevice belongs to the device table and is installed by
     * AuroraUmdFillDeviceFuncs; this reference keeps the definition adjacent
     * to the construction it undoes. */
    (void)AuroraDestroyDevice;

    /* --------------------------------------------------------------------
     * NOT YET DONE -- and deliberately not faked.
     *
     * A real CreateDevice must, at this point, open a kernel channel for the
     * adapter (D3DKMTCreateDevice / D3DKMTCreateContext through the KT
     * callbacks) and stand up the render backend.  Both are blocked on the
     * WDDM render miniport that does not exist yet: pKTCallbacks route to
     * dxgkrnl, and dxgkrnl has no miniport for the AGX render node.  See
     * umd/README.md "The KMD dependency" for what has to land first.
     *
     * The device is therefore constructed, correctly shaped, and returns
     * S_OK -- but every rendering entry point is a trap that reports
     * E_NOTIMPL through pfnSetErrorCb.  That is the honest state: the
     * runtime can create a device and will then cleanly fail every draw,
     * rather than appearing to work.
     * ------------------------------------------------------------------ */

    return S_OK;
}

static VOID APIENTRY
AuroraDestroyDevice(D3D10DDI_HDEVICE hDevice)
{
    AuroraDevice *pDevice = AuroraCastDevice(hDevice);

    if (pDevice == NULL || pDevice->Signature != AURORA_DEVICE_SIGNATURE)
        return;

    /* The storage is the runtime's; only the contents are ours. */
    pDevice->Signature = 0;
    ZeroMemory(pDevice, sizeof *pDevice);
}

/* Exposed for aurora_devicefuncs.c, which owns the table. */
VOID APIENTRY
AuroraUmdDestroyDevice(D3D10DDI_HDEVICE hDevice)
{
    AuroraDestroyDevice(hDevice);
}
