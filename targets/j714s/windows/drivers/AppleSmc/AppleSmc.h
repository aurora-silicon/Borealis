/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>

#include "AppleSmcCore.h"
#include "AppleSmcSessionCore.h"
#include "AppleSmcHw.h"
#include "AppleSmcIoctl.h"

#define APPLE_SMC_TAG 'CmSA'

/*
 * Standalone SMC diagnostic driver (ACPI\NTAS0032). Owns the same ASC
 * mailbox + SRAM resource shape as the AppleSmcGpio miniport's
 * ACPI\NTAS0052 device; the two ACPI devices are mutually exclusive and
 * only one may be published in a given firmware build (both drivers would
 * otherwise fight over one mailbox). This driver exposes only the
 * read-only diagnostic IOCTL surface (AppleSmcIoctl.h); it contains no
 * user-reachable write path.
 */
typedef struct _APPLE_SMC_DEVICE_CONTEXT {
    WDFDEVICE Device;
    APPLE_SMC_HW Hw;
} APPLE_SMC_DEVICE_CONTEXT, *PAPPLE_SMC_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SMC_DEVICE_CONTEXT, AppleSmcGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSmcEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSmcEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleSmcEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleSmcEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleSmcEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleSmcEvtIoDeviceControl;
