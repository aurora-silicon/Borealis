/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleClkCore.h"

#define APPLE_CLK_TAG 'klCA'

/*
 * Generic MMIO window bookkeeping, same shape as AppleSpi3Diag's
 * APPLE_SPI3_MMIO_CONTEXT / AppleDart's APPLE_DART_MMIO_CONTEXT: a mapped
 * base/length pair for one register region reported by ACPI.
 */
typedef struct _APPLE_CLK_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_CLK_MMIO_CONTEXT, *PAPPLE_CLK_MMIO_CONTEXT;

typedef struct _APPLE_CLK_DEVICE_CONTEXT {
    WDFDEVICE Device;

    /* The `/arm-io/mca-switch` register window (m1n1 clk.c:17-25: an
     * adt_path_offset_trace + a 2-cell `reg` property giving base+size).
     * This ACPI node is expected to describe that same window as a single
     * memory resource; see the NEEDS-HARDWARE note in
     * AppleClkEvtPrepareHardware for what is unverified about that. */
    APPLE_CLK_MMIO_CONTEXT MacSwitch;

    /* ntasi_clk_mca_mux_count(MacSwitch.Length) (clk.c:33: mca_clk_size / 4),
     * computed once the window is mapped -- purely a function of the
     * ACPI-reported window length, not a guessed constant. Used only for
     * diagnostic logging until register programming is implemented. */
    ULONG MuxCount;

    BOOLEAN HardwareReady;
} APPLE_CLK_DEVICE_CONTEXT, *PAPPLE_CLK_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_CLK_DEVICE_CONTEXT, AppleClkGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleClkEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleClkEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleClkEvtReleaseHardware;

/*
 * Program every MCA clock-switch mux register using AppleClkCore's ported
 * m1n1 read-modify-write contract (ntasi_clk_mca_mux_write_value /
 * ntasi_clk_mca_mux_offset / ntasi_clk_mca_mux_count).
 *
 * NEEDS-HARDWARE: unimplemented. This would issue one
 * READ_REGISTER_ULONG()/WRITE_REGISTER_ULONG() read-modify-write pair per
 * mux register at Context->MacSwitch.Base + ntasi_clk_mca_mux_offset(i), for
 * i in [0, Context->MuxCount). Before that is safe: (a) the
 * `/arm-io/mca-switch` -> ACPI resource mapping in
 * AppleClkEvtPrepareHardware is an unverified positional assumption, not a
 * confirmed hardware fact (see that function's NEEDS-HARDWARE block), and
 * (b) mis-muxing the audio clock switch on real hardware has a real (if
 * likely non-destructive) blast radius -- wrong NCO routing for the audio
 * subsystem -- that should not be risked on a guess. Fails closed with
 * STATUS_NOT_IMPLEMENTED rather than writing anything.
 */
NTSTATUS
AppleClkProgramMcaMuxes(
    _In_ PAPPLE_CLK_DEVICE_CONTEXT Context
    );
