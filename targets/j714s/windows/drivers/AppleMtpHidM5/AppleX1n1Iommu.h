/* SPDX-License-Identifier: MIT */
/*
 * Shared helper: DMA mapping through the x1n1 hypervisor's paravirt DART
 * hypercalls (SPTM_HVC_DART_*).  Under SPTM the guest cannot program DART
 * MMIO; x1n1 forwards MAP/UNMAP/ATTACH intent to the SPTM T8110 DART
 * endpoints.  This mirrors the Linux guest driver
 * drivers/iommu/apple-dart-x1n1.c (ATTACH level 1 at the aperture base,
 * ATTACH level 2 per 32 MiB block, ENABLE, then MAP runs that never cross a
 * 32 MiB block) using the register-argument HVC transport instead of the
 * sptm2mmio doorbell page.
 */

#pragma once

#include <ntddk.h>

#define APPLE_X1N1_MAGIC            0x78316e31ULL   /* "x1n1" */
#define APPLE_X1N1_HVC_ERROR        (~0ULL)
#define APPLE_X1N1_DART_PAGE_SHIFT  14
#define APPLE_X1N1_DART_PAGE_SIZE   (1ULL << APPLE_X1N1_DART_PAGE_SHIFT)
#define APPLE_X1N1_DART_BLOCK_SHIFT 25
#define APPLE_X1N1_DART_BLOCK_SIZE  (1ULL << APPLE_X1N1_DART_BLOCK_SHIFT)
#define APPLE_X1N1_DART_PROT_RW_CACHED 7U  /* Linux IOMMU_READ|WRITE|CACHE */

/* Assembly stubs (AppleX1n1Hvc.S). */
ULONGLONG AppleX1n1HvcPing(void);
ULONGLONG AppleX1n1HvcDartInit(ULONGLONG DartId);
ULONGLONG AppleX1n1HvcDartAttach(
    ULONGLONG DartId, ULONGLONG Sid, ULONGLONG Iova, ULONGLONG Level);
ULONGLONG AppleX1n1HvcDartMap(
    ULONGLONG DartId, ULONGLONG Sid, ULONGLONG Iova, ULONGLONG GuestPa,
    ULONGLONG Size, ULONGLONG Prot);
ULONGLONG AppleX1n1HvcDartUnmap(
    ULONGLONG DartId, ULONGLONG Sid, ULONGLONG Iova, ULONGLONG Size);
ULONGLONG AppleX1n1HvcDartEnable(
    ULONGLONG DartId, ULONGLONG Sid, ULONGLONG Enable);
ULONGLONG AppleX1n1HvcDartFlush(void);

typedef struct _APPLE_X1N1_DART {
    ULONG DartId;
    ULONG Sid;
    ULONGLONG IovaBase;      /* first usable DVA (16 KiB aligned) */
    ULONGLONG IovaEnd;       /* exclusive */
    ULONGLONG IovaNext;      /* bump allocator; mappings are never reused */
    ULONGLONG AttachedBlock; /* 32 MiB block whose L2 table is attached */
    BOOLEAN AttachedBlockValid;
    BOOLEAN Ready;
    KSPIN_LOCK Lock;
    ULONG MapCount;
    ULONGLONG LastHvcResult;
    ULONG LastHvcOp;
} APPLE_X1N1_DART, *PAPPLE_X1N1_DART;

typedef struct _APPLE_X1N1_DMA_BUFFER {
    PVOID AllocationVa;       /* MmAllocateContiguousMemorySpecifyCache */
    SIZE_T AllocationSize;
    PVOID Va;                 /* 16 KiB aligned view inside the allocation */
    PHYSICAL_ADDRESS Pa;      /* guest physical == x1n1 IPA */
    SIZE_T Size;              /* 16 KiB multiple */
    ULONGLONG Iova;           /* device address programmed in the DART */
    BOOLEAN Mapped;
} APPLE_X1N1_DMA_BUFFER, *PAPPLE_X1N1_DMA_BUFFER;

/* Returns STATUS_SUCCESS when the PING hypercall answers "x1n1". */
NTSTATUS AppleX1n1Probe(void);

/*
 * INIT (+POWERUP) the SPTM DART, disable the stream, attach its level-1
 * table at IovaBase, attach the level-2 table of the first block and
 * enable the stream.  PASSIVE or DISPATCH level.
 */
NTSTATUS AppleX1n1DartOpen(
    PAPPLE_X1N1_DART Dart, ULONG DartId, ULONG Sid,
    ULONGLONG IovaBase, ULONGLONG IovaSize);

/* Map a physically contiguous guest range; allocates the DVA. */
NTSTATUS AppleX1n1DartMap(
    PAPPLE_X1N1_DART Dart, PHYSICAL_ADDRESS Pa, SIZE_T Size,
    ULONGLONG *Iova);

NTSTATUS AppleX1n1DartUnmap(
    PAPPLE_X1N1_DART Dart, ULONGLONG Iova, SIZE_T Size);

/* Contiguous, 16 KiB aligned, zeroed, non-cached buffer mapped in the DART. */
NTSTATUS AppleX1n1DmaAllocate(
    PAPPLE_X1N1_DART Dart, SIZE_T Size, PAPPLE_X1N1_DMA_BUFFER Buffer);

void AppleX1n1DmaFree(
    PAPPLE_X1N1_DART Dart, PAPPLE_X1N1_DMA_BUFFER Buffer);
