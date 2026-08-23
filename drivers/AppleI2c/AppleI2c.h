/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

typedef struct _APPLE_I2C_CONTEXT {
    PUCHAR Registers;
    ULONG RegistersLength;
} APPLE_I2C_CONTEXT, *PAPPLE_I2C_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_I2C_CONTEXT, AppleI2cGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleI2cEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleI2cEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleI2cEvtReleaseHardware;
