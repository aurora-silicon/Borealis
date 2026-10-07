/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "ApplePmgrCore.h"

#define APPLE_PMGR_TAG 'gmPA'

typedef struct _APPLE_PMGR_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_PMGR_MMIO_CONTEXT, *PAPPLE_PMGR_MMIO_CONTEXT;

typedef struct _APPLE_PMGR_CONTEXT {
    WDFDEVICE Device;
    /*
     * NEEDS-HARDWARE: PMGR exposes one PS register per managed device block,
     * at ADT-supplied offsets from this base that we do not have without a
     * real machine's ACPI/_CRS description (or an ACPI _DSD standing in for
     * the ADT's per-device reg list). We map whatever single memory resource
     * ACPI hands us and stop there; ApplePmgrCore.h's register math is
     * exercised only by the host tests until that mapping is known.
     */
    APPLE_PMGR_MMIO_CONTEXT Pmgr;
} APPLE_PMGR_CONTEXT, *PAPPLE_PMGR_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_PMGR_CONTEXT, ApplePmgrGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ApplePmgrEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ApplePmgrEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ApplePmgrEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ApplePmgrEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT ApplePmgrEvtD0Exit;

/*
 * Request a device power-state transition for the PS register at `Offset`
 * from the mapped PMGR base, using ApplePmgrCore's ported m1n1 write/poll
 * contract.
 *
 * NEEDS-HARDWARE: unimplemented. We have no validated PS-register offset map
 * (which offset corresponds to which SoC device block) and no ACPI contract
 * yet for conveying it, so this always fails closed rather than writing an
 * offset we cannot verify against real hardware.
 */
NTSTATUS
ApplePmgrSetDevicePowerState(
    _In_ PAPPLE_PMGR_CONTEXT Context,
    _In_ ULONG Offset,
    _In_ UINT8 TargetMode
    );
