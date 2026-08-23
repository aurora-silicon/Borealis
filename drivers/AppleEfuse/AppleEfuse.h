/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

/*
 * KMDF integration skeleton for the Apple eFuse / nvmem ACPI node
 * (ACPI\NTAS0067).
 *
 * CLEAN-ROOM REIMPLEMENTATION: clean-room reimplementation from documented
 * Apple GPIO/efuse register behavior; the GPL Linux driver
 * (drivers/nvmem/apple-efuses.c) was read as behavioral reference only, no
 * code copied. See AppleEfuseCore.h for the full register-model provenance
 * and README.md for what is/isn't verified against real hardware.
 */

#include <ntddk.h>
#include <wdf.h>

#include "AppleEfuseCore.h"

#define APPLE_EFUSE_TAG 'fEpA'

typedef struct _APPLE_EFUSE_CONTEXT {
    WDFDEVICE Device;
    PUCHAR Base;
    ULONG Length;
    /*
     * Word count for this block instance, derived mechanically from the
     * mapped MMIO resource length (Length / APPLE_EFUSE_WORD_SIZE) -- see
     * AppleEfuseEvtPrepareHardware. This *is* real platform data (the
     * resource length ACPI actually reports), not a guess, unlike
     * AppleGpio's PinCount which has no equivalent ACPI-reported size.
     */
    ULONG WordCount;
} APPLE_EFUSE_CONTEXT, *PAPPLE_EFUSE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(APPLE_EFUSE_CONTEXT, AppleEfuseGetContext);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AppleEfuseEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE AppleEfuseEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AppleEfuseEvtReleaseHardware;

/*
 * Would read one 32-bit fuse word: validate
 * apple_efuse_word_index_is_valid(WordIndex, Context->WordCount), then
 * READ_REGISTER_ULONG at Context->Base +
 * apple_efuse_word_offset(WordIndex).
 *
 * NEEDS-HARDWARE: not wired to any real MMIO read. The register *model*
 * (AppleEfuseCore.c) is derived from documented behavior and is
 * host-tested, but this driver has no confirmed ACPI binding yet for
 * whether ACPI\NTAS0067's _CRS memory resource is actually readable this
 * early (some SoC eFuse blocks may require a power-manager domain to be
 * enabled first, unconfirmed), so this stays fail-closed and always
 * returns STATUS_NOT_IMPLEMENTED.
 */
NTSTATUS
AppleEfuseReadWord(
    _In_ PAPPLE_EFUSE_CONTEXT Context,
    _In_ ULONG WordIndex,
    _Out_ ULONG *Value
    );

/*
 * Would read a contiguous run of fuse words: validate
 * apple_efuse_range_is_valid(WordIndex, Count, Context->WordCount), then
 * READ_REGISTER_ULONG each word in turn into Buffer.
 *
 * NEEDS-HARDWARE: same fail-closed reasoning as AppleEfuseReadWord. Always
 * returns STATUS_NOT_IMPLEMENTED.
 */
NTSTATUS
AppleEfuseReadWords(
    _In_ PAPPLE_EFUSE_CONTEXT Context,
    _In_ ULONG WordIndex,
    _In_ ULONG Count,
    _Out_writes_(Count) ULONG *Buffer
    );
