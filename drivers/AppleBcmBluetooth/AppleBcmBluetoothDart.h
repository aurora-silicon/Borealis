/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_BLUETOOTH_DART_H
#define APPLE_BCM_BLUETOOTH_DART_H

/*
 * Bluetooth's use of the ONE reconciled DART client contract
 * (drivers/AppleBcmCommon/AppleDartClientAbi.h, implemented by
 * AppleDart.sys's AppleDartClientServer.c and consumed through the shared
 * drivers/AppleBcmCommon/AppleBcmDartClient.c library).
 *
 * WHAT THIS REPLACED, AND WHY NOTHING OF IT SURVIVES
 * -------------------------------------------------
 * This file previously declared a Bluetooth-only *proposal*: its own invented
 * interface GUID {C3A2E9F4-6B0D-4E5A-9E3B-6D1B7A2E9F41}, its own public
 * (user-mode-reachable) IOCTL numbers, its own four-phase
 * acquire/reserve/publish/rollback wire protocol, and its own hardcoded copy
 * of the Bluetooth IOVA partition constants in AppleBcmBluetoothDartCore.h.
 * AppleDart.sys implemented none of it, and the Wi-Fi driver had independently
 * designed a different interface for the same job.
 *
 * All of that is now deleted rather than adapted:
 *   - AppleBcmBluetoothDartCore.{c,h}                   removed
 *   - tests/AppleBcmBluetoothDartCoreTests.c            removed
 *   - the invented GUID and IOCTL numbers                removed
 *   - APPLE_BCM_BT_DART_PARTITION_BASE / _LENGTH         removed; the usable
 *     partition is now LEARNED from the provider at acquire time, because a
 *     compiled-in copy of a shared-window constant is exactly how the two
 *     designs drifted apart in the first place.
 *
 * What remains Bluetooth-specific is only this function's identity on the bus
 * and how it lays out its single DMA arena.
 */

#include <ntddk.h>
#include <wdf.h>

#include "../AppleBcmCommon/AppleBcmDartClient.h"

/*
 * PCIe requester ID and DART stream for the Bluetooth function.
 *
 * RID 0x101 is function 01:00.1; SID 1 is shared with Wi-Fi (RID 0x100)
 * because the PCIe node's `iommu-map-mask = <0xff00>` drops the device and
 * function bits, so both radios are one hardware IOMMU group with one
 * TCR/TTBR pair. Cited from
 * linux-asahi arch/arm64/boot/dts/apple/t602x-die0.dtsi:1060-1064
 * (`iommu-map = <0x100 &pcie0_dart_0 1 1>`), and from
 * drivers/AppleBcmWifi/README.md's topology table.
 *
 * Consequence this driver must respect: software partitioning of the IOVA
 * space is accounting, not isolation, and releasing this client must never
 * disturb Wi-Fi's mappings. Both properties are enforced on the provider
 * side; this driver simply never touches an IOVA it was not given.
 */
/*
 * Aliases, NOT independent definitions. The single source of truth is the
 * shared ABI header, which publishes both requester IDs and the shared stream
 * so no client has to reach into AppleDart's private headers for them -- the
 * habit that let the two designs diverge originally. These names exist only
 * because they read better at the Bluetooth call sites.
 */
#define APPLE_BCM_BT_DART_RID NTASI_DART_CLIENT_BLUETOOTH_RID
#define APPLE_BCM_BT_DART_SID NTASI_DART_CLIENT_SID

/*
 * Upper bound on the Bluetooth firmware image this driver will stage. Bounds
 * the arena so a corrupt or hostile manifest cannot request an arbitrarily
 * large contiguous allocation. The real Tokara BCM4388 `.bin` is well under
 * this; a larger file fails closed with a specific log line rather than being
 * truncated.
 */
#define APPLE_BCM_BT_FIRMWARE_MAX_SIZE (4u * 1024u * 1024u)

/*
 * Ceiling for the calibration and PTB blobs, which are pushed over HCI rather
 * than DMA'd and so never touch the arena. The real J414s pair is 18084 bytes
 * (taurus beamforming calibration) and 3144 bytes (PTB); 1 MiB is generous
 * enough to survive a firmware bump and small enough that a corrupt manifest
 * cannot ask the driver for an unbounded non-paged allocation.
 */
#define APPLE_BCM_BT_BLOB_MAX_SIZE (1u * 1024u * 1024u)

/* 16-KiB DART granule, from the handoff descriptor's page_shift == 14. */
#define APPLE_BCM_BT_DART_GRANULE ((ULONG)NTASI_DART_CLIENT_PAGE_SIZE)

#define APPLE_BCM_BT_DART_ALIGN_UP(_value)                                    \
    (((ULONG)(_value) + APPLE_BCM_BT_DART_GRANULE - 1u) &                     \
     ~(APPLE_BCM_BT_DART_GRANULE - 1u))

/*
 * The whole driver uses ONE mapped arena, sub-allocated in software. Every
 * DART MAP costs a SID-1 TLB flush, and that flush serializes a domain Wi-Fi
 * also lives in, so mapping per-buffer would put shared-domain maintenance in
 * the datapath. Layout, in arena order:
 *
 *   [0]                       converged-IPC context + ring state + all rings
 *                             (APPLE_BCM_BT_DMA_SIZE, the same internal
 *                             offsets the synthetic path already uses)
 *   [+DMA_SIZE]               ACL H2D mapped-payload pool
 *   [.. +pool]                ACL D2H mapped-payload pool
 *   [.. +pool]                firmware staging image
 *
 * Sized at runtime from the actual firmware length so the arena is never
 * larger than needed; the worst case (4 MiB firmware) is
 * 0x400000 + 0x40000 + 2*0x24000 == 0x488000, which fits inside Bluetooth's
 * usable partition of 0x7f8000 bytes (510 of 512 pages; the provider keeps a
 * guard page at each end). That headroom is asserted at build time in
 * AppleBcmBluetooth.c rather than assumed here.
 */
#define APPLE_BCM_BT_ACL_POOL_ALIGNED                                         \
    APPLE_BCM_BT_DART_ALIGN_UP(APPLE_BCM_BT_ACL_PAYLOAD_POOL_SIZE)

#endif
