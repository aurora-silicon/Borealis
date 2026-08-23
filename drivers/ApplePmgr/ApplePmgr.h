/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

typedef struct _APPLE_PMGR_CONTEXT {
    PUCHAR Registers;
    ULONG RegistersLength;
} APPLE_PMGR_CONTEXT, *PAPPLE_PMGR_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_PMGR_CONTEXT, ApplePmgrGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ApplePmgrEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ApplePmgrEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ApplePmgrEvtReleaseHardware;
