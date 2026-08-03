/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_DART_PLATFORM_H
#define ASI_APPLE_DISPLAY_DART_PLATFORM_H

#include <ntddk.h>

#include "../AppleDart/AppleDartHandoffCore.h"
#include "../AppleDart/AppleDartInheritedLookupCore.h"
#include "../AppleDart/AppleDartT8110HandoffMmioCore.h"

#define APPLE_DISPLAY_DCP_DART_SID 5u
#define APPLE_DISPLAY_SCANOUT_DART_SID 0u
#define APPLE_DISPLAY_DART_TRANSLATION_BASE UINT64_C(0)
#define APPLE_DISPLAY_DCP_DVA_PREFIX UINT64_C(0x10000000000)
#define APPLE_DISPLAY_DART_IOVA_BASE \
    (APPLE_DISPLAY_DCP_DVA_PREFIX + UINT64_C(0x10000000))
#define APPLE_DISPLAY_DART_IOVA_LENGTH UINT64_C(0x10000000)

typedef struct _APPLE_DISPLAY_DART_PLATFORM {
    PUCHAR Registers;
    SIZE_T RegisterLength;
    PVOID RootVa;
    PHYSICAL_ADDRESS RootPhysical;
    struct ntasi_dart_t8110_handoff_mmio_io Io;
    struct ntasi_dart_t8110_handoff_snapshot Snapshot;
    struct ntasi_dart_handoff_runtime Runtime;
    ULONG Sid;
    BOOLEAN Attached;
} APPLE_DISPLAY_DART_PLATFORM, *PAPPLE_DISPLAY_DART_PLATFORM;

/* Read-only adoption: no stream or page-table register is rewritten. */
NTSTATUS AppleDisplayDartPlatformAttach(
    _Out_ PAPPLE_DISPLAY_DART_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR Registers,
    _In_ SIZE_T RegisterLength, _In_ ULONG Sid);

/* Fails if live mappings remain or a required TLB invalidation fails. */
NTSTATUS AppleDisplayDartPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Platform);

/* Read-only lookup; maps retained L2 pages temporarily and writes nothing. */
NTSTATUS AppleDisplayDartPlatformFindInheritedMapping(
    _In_ PAPPLE_DISPLAY_DART_PLATFORM Platform,
    _In_ uint64_t PhysicalAddress, _In_ uint64_t Length,
    _Out_ uint64_t *DeviceAddress);

/* Read-only pair scan. Exactly one sufficiently large physical run must be
 * mapped at the same DVA in both retained roots. */
NTSTATUS AppleDisplayDartPlatformFindUniqueCommonMapping(
    _In_ PAPPLE_DISPLAY_DART_PLATFORM First,
    _In_ PAPPLE_DISPLAY_DART_PLATFORM Second, _In_ uint64_t MinimumLength,
    _Out_ PHYSICAL_ADDRESS *PhysicalAddress, _Out_ uint64_t *DeviceAddress,
    _Out_ uint64_t *MappedLength);

#endif
