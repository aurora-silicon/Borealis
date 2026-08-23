/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * KMDF half of the hv_xfer bulk channel.  See AppleHvXferIoctl.h for why it
 * lives in the serial driver and how a client reaches it, AppleHvXferCore.h
 * for the doorbell protocol, and AppleSerial/README.md for the full design
 * note (coherency, failure modes, and the live bring-up sequence).
 *
 * EVERYTHING HERE IS DEMAND-START AND FAIL-SOFT.  AppleHvXferInit() returns
 * void on purpose: a failure to create the queue or the symbolic link leaves
 * HvXfer.Available FALSE and the serial port working exactly as before.  No
 * code path in this module runs unless a client sends IOCTL_APPLE_HVXFER_*,
 * and no MMIO is touched until IOCTL_APPLE_HVXFER_ATTACH arrives carrying an
 * explicit doorbell base.  The vUART lifeline is never involved.
 */

#include "AppleHvXferCore.h"
#include "AppleHvXferIoctl.h"

typedef struct _APPLE_HVXFER_CONTEXT {
    /* Set once the IOCTL surface exists.  FALSE means the whole feature is
     * quietly absent -- every control code answers STATUS_NOT_SUPPORTED and
     * nothing else in the driver notices. */
    BOOLEAN Available;
    BOOLEAN Attached;

    WDFQUEUE Queue; /* sequential + PASSIVE_LEVEL; see AppleHvXfer.c */

    ULONGLONG DoorbellBase;
    PUCHAR Regs; /* MmMapIoSpaceEx, PAGE_NOCACHE: emulated MMIO */

    /* Guest-owned window: one contiguous cached allocation, of which a 16 KiB
     * aligned sub-range is what EL2 was told about.  WindowAlloc/AllocSize are
     * what must be freed; Window/WindowPhys/WindowSize are what is in use. */
    PVOID WindowAlloc;
    SIZE_T WindowAllocSize;
    PUCHAR Window;
    ULONGLONG WindowPhys;
    ULONG WindowSize;
    ULONG WindowMode; /* APPLE_HVXFER_WINDOW_* */
    ULONG MaxXfer;

    /* Identification block from the last successful probe. */
    ULONG Id;
    ULONG ProtocolVersion;
    ULONG Features;
    ULONG PageSize;
    ULONG ProbeReason;

    /* Last completion and driver-side counters. */
    LONG LastStatus;
    ULONG LastResult;
    ULONG DeviceSeq;
    ULONG DeviceErrors;
    ULONG Commands;
    ULONG LocalRejects;
    ULONGLONG BytesToGuest;
    ULONGLONG BytesToHost;
} APPLE_HVXFER_CONTEXT, *PAPPLE_HVXFER_CONTEXT;

struct _APPLE_SERIAL_CONTEXT;

/* Best-effort. Never fails the caller; see the header comment. */
VOID AppleHvXferInit(WDFDEVICE Device, PAPPLE_HVXFER_CONTEXT Context);

/* Undo any attachment. Safe to call when nothing was ever attached, and safe
 * to call twice. Must run at PASSIVE_LEVEL. */
VOID AppleHvXferTeardown(PAPPLE_HVXFER_CONTEXT Context);

/* TRUE if this control code belongs to the bulk channel rather than to the
 * serial port. Used by AppleSerialEvtIoDeviceControl to decide whether to
 * forward the request to the passive queue. */
BOOLEAN AppleHvXferOwnsIoctl(ULONG IoControlCode);

/* Hand a request to the channel's own queue. Always takes ownership (returning
 * TRUE), completing the request itself if it cannot be forwarded, so the
 * caller must return without touching it again. */
BOOLEAN AppleHvXferForward(PAPPLE_HVXFER_CONTEXT Context, WDFREQUEST Request);

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AppleHvXferEvtIoDeviceControl;
