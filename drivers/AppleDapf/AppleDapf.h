/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleDapfCore.h"

#define APPLE_DAPF_TAG 'fpaD'

/*
 * Generic MMIO window bookkeeping, same shape as AppleSpi3Diag's
 * APPLE_SPI3_MMIO_CONTEXT / AppleDart's APPLE_DART_MMIO_CONTEXT: a mapped
 * base/length pair for one register region reported by ACPI.
 */
typedef struct _APPLE_DAPF_MMIO_CONTEXT {
    PUCHAR Base;
    ULONG Length;
} APPLE_DAPF_MMIO_CONTEXT, *PAPPLE_DAPF_MMIO_CONTEXT;

typedef struct _APPLE_DAPF_DEVICE_CONTEXT {
    WDFDEVICE Device;

    /* The DAPF instance's MMIO window (m1n1 dapf.c:103-107: the `index`-th
     * `reg` cell of the associated DART ADT node -- see
     * AppleDapfCore.h's ntasi_dapf_known_entries for which `index` each
     * known instance path uses). This ACPI node is expected to describe
     * that same window as a single memory resource; see the NEEDS-HARDWARE
     * note in AppleDapfEvtPrepareHardware for what is unverified about
     * that. */
    APPLE_DAPF_MMIO_CONTEXT Dapf;

    /*
     * Which config-record layout/generation this instance is (T8020,
     * T6000, T8110, or unknown) is an ADT `compatible`-string fact
     * (dapf.c:109-118) this skeleton does not have access to. Left
     * NTASI_DAPF_GEN_UNKNOWN until EvtDevicePrepareHardware's
     * NEEDS-HARDWARE block is filled in with a real generation selection
     * (see ntasi_dapf_generation_from_compatible()).
     */
    enum ntasi_dapf_generation Generation;

    BOOLEAN HardwareReady;
} APPLE_DAPF_DEVICE_CONTEXT, *PAPPLE_DAPF_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_DAPF_DEVICE_CONTEXT, AppleDapfGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleDapfEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleDapfEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleDapfEvtReleaseHardware;

/*
 * Program every DAPF config record using AppleDapfCore's ported m1n1
 * register-offset/stride/r0-packing contract
 * (ntasi_dapf_entry_offset/ntasi_dapf_r0_value, plus the generation's
 * config-record layout and *_config_count validator).
 *
 * NEEDS-HARDWARE: unimplemented. This would issue one
 * WRITE_REGISTER_ULONG()/WRITE_REGISTER_ULONG64() sequence per config
 * record at Context->Dapf.Base + ntasi_dapf_entry_offset(i) +
 * {NTASI_DAPF_REG_R0, _R4, _START, _END[, _R20 for T8110]}, for i in
 * [0, record_count), where the record array itself comes from an ADT
 * property ("filter-data-instance-0" for T8020/T6000,
 * "dapf-instance-0" for T8110, dapf.c:25,61) this repository has no
 * ACPI-equivalent source for. Before that is safe: (a) which DART `reg`
 * cell / ACPI resource is this DAPF instance's MMIO base is unverified
 * (see AppleDapfEvtPrepareHardware's NEEDS-HARDWARE block), (b) the
 * generation/layout dispatch (T8020 vs. T6000 vs. T8110) has no ADT
 * `compatible`-string source on this platform yet, and (c) the
 * config-record data itself has no ACPI `_DSD`-equivalent source. DAPF
 * gates DMA-adjacent security config for its DART, so writing it with a
 * guessed layout, base, or record data is not an acceptable risk. Fails
 * closed with STATUS_NOT_IMPLEMENTED rather than writing anything.
 */
NTSTATUS
AppleDapfProgramEntries(
    _In_ PAPPLE_DAPF_DEVICE_CONTEXT Context
    );
