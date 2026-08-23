/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSioEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleSioEvtPrepareHardware;
