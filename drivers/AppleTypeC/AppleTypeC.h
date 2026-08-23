/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleTypeCCore.h"

#define APPLE_TYPEC_TAG 'CTpA'

typedef struct _APPLE_TYPEC_DEVICE_CONTEXT {
    WDFDEVICE Device;
    WDFINTERRUPT Interrupt;

    /*
     * TPS6598x is register-addressed over I2C (most machines) or SPMI (some)
     * -- see AppleTypeCCore.h's file comment. This skeleton only detects
     * which serial-bus connection resource ACPI's \_CRS assigned; it does
     * not open an SPB I2C target or drive the SPMI register-select
     * indirection (apple-spmi-core, a separate driver directory, owns that
     * transport codec). No connection ID is ever invented -- these fields
     * are populated only from the resource list the PnP manager provides.
     */
    BOOLEAN I2cConnectionFound;
    ULONG I2cConnectionIdLowPart;
    LONG I2cConnectionIdHighPart;
    ULONG InterruptResourceCount;

    ULONG InterruptCount;
} APPLE_TYPEC_DEVICE_CONTEXT, *PAPPLE_TYPEC_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_TYPEC_DEVICE_CONTEXT,
                                    AppleTypeCGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleTypeCEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleTypeCEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleTypeCEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleTypeCEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleTypeCEvtDeviceD0Exit;
EVT_WDF_INTERRUPT_ISR AppleTypeCEvtInterruptIsr;
EVT_WDF_INTERRUPT_DPC AppleTypeCEvtInterruptDpc;
