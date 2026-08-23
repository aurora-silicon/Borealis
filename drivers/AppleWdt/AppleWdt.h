/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleWdtCore.h"

#define APPLE_WDT_TAG 'tdWA'

/*
 * MMIO region for one watchdog's register block (primary or, when
 * apple_wdt_has_secondary() holds, the secondary control register).
 */
typedef struct _APPLE_WDT_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_WDT_MMIO_CONTEXT, *PAPPLE_WDT_MMIO_CONTEXT;

typedef struct _APPLE_WDT_CONTEXT {
    WDFDEVICE Device;
    APPLE_WDT_MMIO_CONTEXT Primary;
    APPLE_WDT_MMIO_CONTEXT Secondary;
    BOOLEAN SecondaryPresent;
    ULONG WdtVersion;
} APPLE_WDT_CONTEXT, *PAPPLE_WDT_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_WDT_CONTEXT, AppleWdtGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleWdtEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleWdtEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleWdtEvtReleaseHardware;

/*
 * Would arm the watchdog to force a reset after AlarmTicks ticks, by writing
 * apple_wdt_reboot_program(AlarmTicks) to the mapped primary MMIO region.
 *
 * NEEDS-HARDWARE: not wired to any real MMIO write. wdt.c's own README
 * calls an unmodeled/incorrect WDT write a recurring uncontrolled-reset
 * failure mode, so this stays fail-closed until the primary register base,
 * the ACPI-side equivalent of the ADT `wdt-version` property, and the
 * secondary-watchdog register location (when present) are confirmed against
 * real hardware. Always returns STATUS_NOT_IMPLEMENTED.
 */
NTSTATUS
AppleWdtArmReboot(
    _In_ PAPPLE_WDT_CONTEXT Context,
    _In_ ULONG AlarmTicks
    );

/*
 * Would disable the primary (and, per apple_wdt_has_secondary(), secondary)
 * watchdog by writing apple_wdt_ctl_disable_value() to WDT_CTL.
 *
 * NEEDS-HARDWARE: same fail-closed reasoning as AppleWdtArmReboot. Always
 * returns STATUS_NOT_IMPLEMENTED.
 */
NTSTATUS
AppleWdtDisable(
    _In_ PAPPLE_WDT_CONTEXT Context
    );
