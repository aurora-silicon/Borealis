/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>
/* IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION, which the DEVICE_CONTROL
 * preprocess must recognize; gpioclx.h does not pull it in. */
#include <gpio.h>
#include <gpioclx.h>
/* Defines GUID_DEVINTERFACE_APPLE_SMC's storage in this driver, so the SMC
 * device interface below is a real symbol and not just a declaration. */
#include <initguid.h>

#include "../AppleSmc/AppleSmcHw.h"
/* GUID_DEVINTERFACE_APPLE_SMC: the interface this miniport publishes so
 * AppleSmcBattery.sys, which lives on a different devnode and owns no SMC
 * resources, can reach the read-only diagnostic surface. */
#include "../AppleSmc/AppleSmcIoctl.h"
#include "AppleSmcGpioCore.h"
#include "AppleSmcGpioIoctl.h"
#include "AppleSmcGpioTelemetry.h"

/*
 * GpioClx client miniport for the SMC GPIO block (\_SB.SMCG,
 * ACPI\NTAS0052). One bank of NTASI_SMCGPIO_TOTAL_PINS pins, output-only,
 * no interrupts; the only two servable pins are the J414s MTP reset lines
 * (25 = afe-reset, 26 = stm-reset). See AppleSmcGpioCore.h for the pinned
 * key map and README.md for the architecture.
 */
typedef struct _APPLE_SMCGPIO_CONTEXT {
    WDFDEVICE Device;
    APPLE_SMC_HW Hw;
    UINT64 ConnectedMask;

    /*
     * Counters behind the desktop-readable record.  key_reads_* is the point:
     * no SMC key has ever been read from Windows on this machine, and the
     * miniport is the only place that can observe one.
     */
    UINT32 BootAttempts;
    UINT32 BootSuccesses;
    UINT32 KeyReadsAttempted;
    UINT32 KeyReadsSucceeded;
    UINT32 PinWrites;
    /* Diagnostic calls serviced by the DEVICE_CONTROL preprocess -- the
     * battery transport's delivery path, since GpioClx never routes the
     * diagnostic IOCTL for a device-interface handle. */
    UINT32 DiagPreprocessServed;

    /*
     * The record itself, plus the copy last written, so the IOCTL path only
     * rewrites the registry when something material actually changed.  See
     * AppleSmcGpioTelemetry.h for the layout and for why session_boot_status
     * and shmem_address exist nowhere else.
     */
    struct apple_smc_gpio_start_telemetry_v1 StartTelemetry;
    struct apple_smc_gpio_start_telemetry_v1 PublishedTelemetry;
} APPLE_SMCGPIO_CONTEXT, *PAPPLE_SMCGPIO_CONTEXT;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleSmcGpioEvtDeviceAdd;
EVT_WDF_DRIVER_UNLOAD AppleSmcGpioEvtDriverUnload;
/* Serves the diagnostic surface on the device-interface handle ahead of
 * GpioClx's queues; passes everything else down unchanged. */
EVT_WDFDEVICE_WDM_IRP_PREPROCESS AppleSmcGpioEvtWdmIoctlPreprocess;

GPIO_CLIENT_PREPARE_CONTROLLER AppleSmcGpioPrepareController;
GPIO_CLIENT_RELEASE_CONTROLLER AppleSmcGpioReleaseController;
GPIO_CLIENT_START_CONTROLLER AppleSmcGpioStartController;
GPIO_CLIENT_STOP_CONTROLLER AppleSmcGpioStopController;
GPIO_CLIENT_QUERY_CONTROLLER_BASIC_INFORMATION
    AppleSmcGpioQueryControllerBasicInformation;
GPIO_CLIENT_ENABLE_INTERRUPT AppleSmcGpioEnableInterrupt;
GPIO_CLIENT_DISABLE_INTERRUPT AppleSmcGpioDisableInterrupt;
GPIO_CLIENT_MASK_INTERRUPTS AppleSmcGpioMaskInterrupts;
GPIO_CLIENT_UNMASK_INTERRUPT AppleSmcGpioUnmaskInterrupt;
GPIO_CLIENT_QUERY_ACTIVE_INTERRUPTS AppleSmcGpioQueryActiveInterrupts;
GPIO_CLIENT_CLEAR_ACTIVE_INTERRUPTS AppleSmcGpioClearActiveInterrupts;
GPIO_CLIENT_CONNECT_IO_PINS AppleSmcGpioConnectIoPins;
GPIO_CLIENT_DISCONNECT_IO_PINS AppleSmcGpioDisconnectIoPins;
GPIO_CLIENT_READ_PINS_MASK AppleSmcGpioReadGpioPinsUsingMask;
GPIO_CLIENT_WRITE_PINS_MASK AppleSmcGpioWriteGpioPinsUsingMask;
GPIO_CLIENT_CONTROLLER_SPECIFIC_FUNCTION
    AppleSmcGpioControllerSpecificFunction;
