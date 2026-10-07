/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>

#include "AppleKbdBacklightCore.h"
#include "AppleKbdBacklightIoctl.h"
#include "AppleKbdBacklightPlatform.h"

/*
 * ACPI\NTAS0051 (\_SB.KBL0) publishes exactly two memory resources, in this
 * order, and nothing else:
 *   0: fpwm0 register block   (J414s: 0x39b030000, 0x4000)
 *   1: pmgr_east PS page      (J414s: 0x290280000, 0x1000)
 * The driver maps only what ACPI hands it and never fabricates an address;
 * the PS register offsets inside window 1 are the pinned t602x-pmgr.dtsi
 * offsets carried by AppleKbdBacklightCore.h.
 */
#define APPLE_KBL_MEMORY_RESOURCE_COUNT 2u

/* m1n1 pmgr.c poll budget: bounded iterations, 1us stall per iteration. */
#define APPLE_KBL_PMGR_POLL_ITERATIONS 10000u
#define APPLE_KBL_PMGR_POLL_STALL_US   1u

#define APPLE_KBL_DEFAULT_BRIGHTNESS 128u
#define APPLE_KBL_PARAMETER_NAME     L"DefaultBrightness"

typedef struct _APPLE_KBL_MMIO {
    PUCHAR Base;
    ULONG Length;
    ULONGLONG Physical;
} APPLE_KBL_MMIO, *PAPPLE_KBL_MMIO;

typedef struct _APPLE_KBL_DEVICE_CONTEXT {
    WDFDEVICE Device;
    APPLE_KBL_MMIO Pwm;
    APPLE_KBL_MMIO Pmgr;
    const APPLE_KBL_PLATFORM *Platform;
    /* Current logical brightness, applied on entry to D0. */
    ULONG Brightness;
    /* PS snapshot of ps_fpwm0 before this driver's first power-up, so D0
     * exit can put the domain back instead of leaking it on. */
    ULONG InitialFpwm0Ps;
    BOOLEAN InitialFpwm0PsValid;
    /* Set only after the PMGR chain has settled ACTIVE; every FPWM MMIO
     * access is gated on it. */
    BOOLEAN PoweredOn;
} APPLE_KBL_DEVICE_CONTEXT, *PAPPLE_KBL_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
    APPLE_KBL_DEVICE_CONTEXT,
    AppleKblGetDeviceContext
    );

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleKblEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleKblEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleKblEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AppleKblEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleKblEvtD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleKblEvtIoDeviceControl;
