/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DART_X1N1_PLATFORM_H
#define ASI_APPLE_DART_X1N1_PLATFORM_H
#include <ntddk.h>
#include "AppleDartX1n1Core.h"

typedef struct _APPLE_DART_X1N1_PLATFORM APPLE_DART_X1N1_PLATFORM;
typedef struct _APPLE_DART_X1N1_RETAINED {
    struct asi_dart_x1n1_snapshot Snapshot;
    struct asi_dart_x1n1_run *Storage;
} APPLE_DART_X1N1_RETAINED;

/* Alias must come from a validated translated platform resource; this code
 * does not invent MMIO addresses or grant itself access to DART registers. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS AppleDartX1n1PlatformCreate(PHYSICAL_ADDRESS Alias, SIZE_T Length,
                                    APPLE_DART_X1N1_PLATFORM **Result);
/* Calls are setup-only and serialized. Expected aperture comes from the same
 * board profile/resource grant as DartId/Sid, not from untrusted firmware. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS AppleDartX1n1PlatformReadRetained(APPLE_DART_X1N1_PLATFORM *Platform,
                                         ULONG DartId, ULONG Sid,
                                         UINT64 DvaBase, UINT64 DvaSize,
                                         APPLE_DART_X1N1_RETAINED *Result);
/* Readers must be quiesced before releasing a snapshot or the provider.
 * Neither operation sends a command or changes a firmware mapping. */
_IRQL_requires_(PASSIVE_LEVEL)
VOID AppleDartX1n1RetainedRelease(APPLE_DART_X1N1_RETAINED *Retained);
_IRQL_requires_(PASSIVE_LEVEL)
VOID AppleDartX1n1PlatformDestroy(APPLE_DART_X1N1_PLATFORM *Platform);
#endif
