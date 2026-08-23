/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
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

#ifdef AURORA_UMD_DIAG
    /* Diag build only: record that the runtime reached a trapped entry, and
     * the running hit count.  The typed traps share addresses, so this cannot
     * name the slot -- but "how many device functions did the runtime call
     * after CreateDevice before giving up" is exactly the measurement that
     * separates 'the runtime rejected the adapter' (zero hits) from 'the
     * runtime hit the honest E_NOTIMPL skeleton' (nonzero).  Capped so a
     * pathological caller cannot flood the log. */
    if (pDevice->UnimplementedHits <= 64)
        AURORA_UMD_DIAG_TRACE("TrapHit.count",
                              (unsigned long)pDevice->UnimplementedHits);
#endif

    if (pDevice->UMCallbacks.pfnSetErrorCb != NULL)
        pDevice->UMCallbacks.pfnSetErrorCb(pDevice->hRTCoreLayer, hr);
}

VOID APIENTRY
AuroraUmdTrapVoid(D3D10DDI_HDEVICE hDevice)
{
    AuroraUmdReportError(hDevice, E_NOTIMPL);
}

/* ---------------------------------------------------------------------------
 * Destructors get a SILENT trap, and this is a correctness fix rather than a
 * tidiness one.
 *
 * The honest-refusal pattern -- report E_NOTIMPL through pfnSetErrorCb so the
 * caller learns the entry does nothing -- is right for every entry that has a
 * caller who can still act on the answer.  A destructor has no such caller:
 *
 *   - It cannot fail.  The runtime is tearing the object down and will free
 *     its own storage whatever the driver says, so a refusal refuses nothing.
 *   - Reporting sets the device's error state *during teardown*, which is the
 *     worst moment for it: an error observed while a device is being destroyed
 *     can escalate into device-removed handling that re-enters a half-destroyed
 *     device.  A diagnostic becomes a fault.
 *   - And it is not even true.  The paired pfnCreateX was itself a trap, so it
 *     created nothing.  Destroying nothing *succeeded*.  "Nothing to do" here
 *     is not a refusal -- it is the correct and complete implementation.
 *
 * This is the same shape as a defect found in the sibling miniport, where
 * DxgkDdiPreemptCommand bugchecks 0x119 on any error return, so the
 * STATUS_NOT_IMPLEMENTED that was right for every other DDI would have downed
 * the machine.  The transferable lesson is that a uniform failure convention
 * is itself a hazard: the entries where refusing is worse than doing nothing
 * have to be found deliberately, because the convention hides them.
 *
 * THE OBLIGATION THIS CREATES.  A silent destructor is only correct while its
 * constructor is also a trap.  Implementing pfnCreateX without pfnDestroyX
 * turns "nothing to free" into a leak, so the two must move together.
 * AuroraUmdCheckDestroyPairing() enforces that at device-create time rather
 * than leaving it to reviewer memory.
 * ------------------------------------------------------------------------- */
VOID APIENTRY
AuroraUmdTrapDestroyVoid(D3D10DDI_HDEVICE hDevice)
{
    (void)hDevice;
    /* Deliberately silent.  Do not add logging here either: this runs on every
     * teardown of every object the driver never created, and on a device with
     * thousands of objects that is thousands of debugger writes during the one
     * phase where the process is least able to absorb them. */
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
