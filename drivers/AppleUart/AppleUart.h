/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleUartCore.h"

#define APPLE_UART_TAG 'UtpA'

typedef struct _APPLE_UART_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_UART_MMIO_CONTEXT, *PAPPLE_UART_MMIO_CONTEXT;

typedef struct _APPLE_UART_CONTEXT {
    WDFDEVICE Device;
    APPLE_UART_MMIO_CONTEXT Mmio;
    /*
     * NEEDS-HARDWARE: a bare ACPI\NTAS0022 match does not say whether a
     * given instance is the s5l debug UART (/arm-io/uartN) or the
     * dockchannel UART (/arm-io/dockchannel-uart) -- apple_uart.h models
     * both with different register maps. Real firmware/ADT data is required
     * to set this correctly; it is left FALSE (s5l) as an arbitrary but
     * clearly-labelled default, never asserted as verified.
     */
    BOOLEAN IsDockChannel;
    BOOLEAN HardwareReady;
    ULONG BytesTransmitted;
    ULONG BytesReceived;
    ULONG TransferErrors;
} APPLE_UART_CONTEXT, *PAPPLE_UART_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_UART_CONTEXT, AppleUartGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleUartEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleUartEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleUartEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleUartEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleUartEvtD0Exit;
