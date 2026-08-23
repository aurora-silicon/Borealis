/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#pragma once

#include <ntddk.h>
#include <wdf.h>

#include "AppleSmcCore.h"
#include "AppleSmcSessionCore.h"

/*
 * KMDF binding for the SMC ASC mailbox + SRAM windows, shared between
 * AppleSmc.sys (ACPI\NTAS0032, standalone diagnostic driver) and
 * AppleSmcGpio.sys (ACPI\NTAS0052, GpioClx miniport). Exactly one of the
 * two ACPI devices may be published at a time: both describe the same
 * mailbox hardware and concurrent RTKit clients would corrupt each other.
 *
 * Resource contract (integration/hardware/m2-pro/project-mu/SMCG.asl):
 *
 *   memory[0]  ASC CPU block with its mailbox at +0x8000, length 0xC000
 *              (t602x-die0.dtsi:330-335 smc@2a2400000 "smc" +
 *               :317-319 smc_mbox: mbox@2a2408000 = smc + 0x8000)
 *   memory[1]  coprocessor SRAM, length 0x100000
 *              (t602x-die0.dtsi:332-334 "sram" 0x2a3e00000)
 *   at most one interrupt (GSIV 865, recv-not-empty). The transport is
 *   strictly polled; the interrupt is never connected by this driver.
 *
 * Anything else in _CRS fails device start: the tables and the driver
 * would disagree about the platform.
 */

#define APPLE_SMC_MAILBOX_OFFSET 0x8000u
#define APPLE_SMC_ASC_WINDOW_MIN (APPLE_SMC_MAILBOX_OFFSET + 0x4000u)
#define APPLE_SMC_SRAM_WINDOW_MIN NTASI_SMC_SHMEM_SIZE

/*
 * Poll budgets. Every wait in the session core is bounded by these; the
 * ASC send path stalls 1us per poll, so the send bound is ~100 ms and a
 * command/boot wait is capped at ~500k register reads -- the same order as
 * Linux's SMC_TIMEOUT_MS = 500 (macsmc.c:45).
 */
#define APPLE_SMC_ASC_POLL_LIMIT 100000u
#define APPLE_SMC_SESSION_POLL_LIMIT 500000u

typedef struct _APPLE_SMC_HW_MMIO {
    PUCHAR Base;
    ULONG Length;
    ULONGLONG Physical;
} APPLE_SMC_HW_MMIO, *PAPPLE_SMC_HW_MMIO;

typedef struct _APPLE_SMC_HW {
    APPLE_SMC_HW_MMIO Asc;   /* combined ASC + mailbox window */
    APPLE_SMC_HW_MMIO Sram;  /* shared-memory aperture */
    ULONG InterruptResourceCount;
    BOOLEAN Mapped;
    BOOLEAN SessionUp;
    struct ntasi_asc_transport Transport;
    struct ntasi_smc_session Session;
} APPLE_SMC_HW, *PAPPLE_SMC_HW;

/* Map and validate the _CRS windows. Fails closed on any surprise. */
NTSTATUS
AppleSmcHwPrepare(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ WDFCMRESLIST ResourcesTranslated
    );

VOID
AppleSmcHwRelease(
    _Inout_ PAPPLE_SMC_HW Hw
    );

/*
 * Boot the SMC session (RTKit handshake + SMC_INITIALIZE + shared-memory
 * capture). PASSIVE_LEVEL only; bounded. Idempotent for an already-up
 * session.
 */
NTSTATUS
AppleSmcHwStart(
    _Inout_ PAPPLE_SMC_HW Hw
    );

/*
 * Detach without stopping the coprocessor: the SMC is the system PMU and
 * must keep running after the driver goes away. This only marks the
 * session down; no sleep or CPU-stop message is ever sent.
 */
VOID
AppleSmcHwStop(
    _Inout_ PAPPLE_SMC_HW Hw
    );

BOOLEAN
AppleSmcHwIsUp(
    _In_ PAPPLE_SMC_HW Hw
    );

NTSTATUS
AppleSmcHwWriteU32(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint32_t Value
    );

/* WRITE_KEY at the key's own width (1..4 bytes; fan mode ui8 / target flt). */
NTSTATUS
AppleSmcHwWriteSmall(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_reads_bytes_(Size) const UCHAR *Data,
    _In_ UCHAR Size
    );

NTSTATUS
AppleSmcHwRead(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ UCHAR Size,
    _Out_writes_bytes_(Size) PUCHAR Out
    );

NTSTATUS
AppleSmcHwGetKeyByIndex(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Index,
    _Out_ uint32_t *KeyOut
    );

NTSTATUS
AppleSmcHwGetKeyInfo(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _Out_ struct ntasi_smc_key_info *Info
    );

/* Session-core result -> NTSTATUS. */
NTSTATUS
AppleSmcHwStatusFromSession(
    _In_ int SessionResult
    );
