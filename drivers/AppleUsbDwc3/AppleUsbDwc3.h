/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleUsbDwc3Core.h"

#define APPLE_USB_DWC3_TAG '3CDA'

/*
 * One mapped MMIO window. AppleUsbDwc3EvtDevicePrepareHardware fills this in
 * from whatever CM_PARTIAL_RESOURCE_DESCRIPTOR the PnP manager hands the
 * driver (sourced from the ACPI\NTAS0040 device's _CRS) -- the base address
 * and length are never guessed or hardcoded here.
 */
typedef struct _APPLE_USB_DWC3_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_USB_DWC3_MMIO_CONTEXT, *PAPPLE_USB_DWC3_MMIO_CONTEXT;

typedef struct _APPLE_USB_DWC3_DEVICE_CONTEXT {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;
    APPLE_USB_DWC3_MMIO_CONTEXT Mmio;
    BOOLEAN HardwareMapped;
    BOOLEAN ControllerBroughtUp;
    enum ntasi_dwc3_prtcap RequestedRole;
    ULONG InterruptCount;
    ULONG SpuriousInterrupts;
} APPLE_USB_DWC3_DEVICE_CONTEXT, *PAPPLE_USB_DWC3_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_USB_DWC3_DEVICE_CONTEXT,
                                    AppleUsbDwc3GetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleUsbDwc3EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleUsbDwc3EvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleUsbDwc3EvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleUsbDwc3EvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleUsbDwc3EvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR AppleUsbDwc3EvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleUsbDwc3EvtInterruptDpc;
