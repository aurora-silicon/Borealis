/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

typedef struct _APPLE_SPMI_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_SPMI_MMIO_CONTEXT, *PAPPLE_SPMI_MMIO_CONTEXT;

typedef struct _APPLE_SPMI_CONTEXT {
    APPLE_SPMI_MMIO_CONTEXT Registers;
} APPLE_SPMI_CONTEXT, *PAPPLE_SPMI_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_SPMI_CONTEXT, AppleSpmiGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSpmiEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSpmiEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleSpmiEvtReleaseHardware;
