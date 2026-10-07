/* SPDX-License-Identifier: MIT */
#pragma once
#include "../AppleCentauriCommon/Centauri.h"
typedef struct _CEN_DART CEN_DART;
typedef struct _CEN_DART_STATS {
    ULONG Batches, Maps, Unmaps, Allocations, LiveAllocations, Poisoned;
    LONG LastBatchStatus;
    ULONG LastBatchDone, LastBatchCount;
} CEN_DART_STATS;
NTSTATUS CenDartCreate(CEN_DART **Result);
NTSTATUS CenDartAllocate(CEN_DART *Dart, ULONG Sid, SIZE_T Length, CEN_DMA *Buffer);
/* Only for buffers never exposed to an endpoint. Firmware/radio owners must
 * retain published buffers until their separate hardware quiescence proof. */
NTSTATUS CenDartFreeUnpublished(CEN_DART *Dart, CEN_DMA *Buffer);
NTSTATUS CenDartPublish(CEN_DART *Dart, CEN_DMA *Buffer);
VOID CenDartStatistics(CEN_DART *Dart, CEN_DART_STATS *Stats);
/* Refuses destruction while any allocation remains, including quarantine. */
NTSTATUS CenDartDestroy(CEN_DART *Dart);

/* Read-only platform preflight: arms an ACPI reset token; no port writes. */
NTSTATUS CenDartArmReset(CEN_DART *Dart, UINT64 Result[4]);
VOID CenDartResetSnapshot(CEN_DART *Dart, UINT64 Result[4], UINT64 *Cleanup);
