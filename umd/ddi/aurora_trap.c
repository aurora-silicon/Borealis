/* SPDX-License-Identifier: MIT
 *
 * Typed traps for D3D11 device-function entries that are not implemented yet.
 *
 * WHY THIS EXISTS, AND WHY IT IS SOUND ONLY ON ARM64
 * --------------------------------------------------
 * D3D11DDI_DEVICEFUNCS is 150 function pointers wide (MEASURED: ARM64,
 * WDK 26100.6584, D3D11DDI_MINOR_HEADER_VERSION 3 -- sizeof is 1200 bytes).
 * Leaving an entry NULL is not an option: the D3D11 runtime calls the pointers
 * unconditionally, so a NULL entry is a null-call inside the application's
 * process, and a garbage entry is worse.  Every slot must therefore hold a
 * callable address from the moment CreateDevice returns.
 *
 * Each trap below is declared taking only `D3D10DDI_HDEVICE hDevice`, yet is
 * installed in slots whose real signatures take many more arguments.  On
 * AArch64 that is well defined in practice for this specific use:
 *
 *   - AAPCS64 is caller-cleanup.  There is no stdcall-style callee stack
 *     adjustment that could desynchronise the stack pointer, which is exactly
 *     what makes the same trick unsound on 32-bit x86.
 *   - The first parameter of every D3D11 device function is the device handle,
 *     and D3D10DDI_HDEVICE is a single pointer-sized member, so it arrives in
 *     x0 under the same rule whatever follows it.
 *   - Surplus arguments in x1-x7 and on the stack are simply not read.
 *
 * That is a deliberate, bounded use of a calling-convention property, not an
 * accident, and it is the reason aurora_ddi.h hard-errors on non-ARM64 targets.
 * (Reasoning from the AAPCS64 procedure call standard, not from something read
 * in a Microsoft header.)
 *
 * Taking hDevice buys the one thing that matters: a VOID-returning DDI entry
 * has no way to signal failure except pfnSetErrorCb, and pfnSetErrorCb needs
 * the device.  Without it an unimplemented entry would return silently and the
 * runtime would proceed as though the call had succeeded -- producing corrupt
 * rendering instead of a clean device-removed error.
 */

#include "aurora_ddi.h"

VOID
AuroraUmdReportError(D3D10DDI_HDEVICE hDevice, HRESULT hr)
{
    AuroraDevice *pDevice = AuroraCastDevice(hDevice);

    if (pDevice == NULL || pDevice->Signature != AURORA_DEVICE_SIGNATURE)
        return;

    InterlockedIncrement(&pDevice->UnimplementedHits);

    if (pDevice->UMCallbacks.pfnSetErrorCb != NULL)
        pDevice->UMCallbacks.pfnSetErrorCb(pDevice->hRTCoreLayer, hr);
}

VOID APIENTRY
AuroraUmdTrapVoid(D3D10DDI_HDEVICE hDevice)
{
    AuroraUmdReportError(hDevice, E_NOTIMPL);
}

HRESULT APIENTRY
AuroraUmdTrapHresult(D3D10DDI_HDEVICE hDevice)
{
    AuroraUmdReportError(hDevice, E_NOTIMPL);
    return E_NOTIMPL;
}

/* A zero private size would make the runtime hand back a zero-length block
 * that the matching pfnCreate* would then write through.  Returning a valid,
 * minimally sized allocation keeps the failure inside pfnCreate*, where the
 * DDI has an error path, instead of in the runtime's allocator. */
SIZE_T APIENTRY
AuroraUmdTrapSizeT(D3D10DDI_HDEVICE hDevice)
{
    AuroraUmdReportError(hDevice, E_NOTIMPL);
    return (SIZE_T)AURORA_UMD_PRIVATE_ALIGN;
}

BOOL APIENTRY
AuroraUmdTrapBool(D3D10DDI_HDEVICE hDevice)
{
    AuroraUmdReportError(hDevice, E_NOTIMPL);
    return FALSE;
}

UINT APIENTRY
AuroraUmdTrapUint(D3D10DDI_HDEVICE hDevice)
{
    AuroraUmdReportError(hDevice, E_NOTIMPL);
    return 0u;
}
