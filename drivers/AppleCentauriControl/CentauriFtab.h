/* SPDX-License-Identifier: MIT */
#pragma once
#include <ntddk.h>
/* Validation failures to reject before publication: short header/table,
 * zero/excess count, duplicate tags, zero payload, payload inside the table,
 * offset+length overflow, truncated primary payload, sparse extent >64MiB,
 * and a secondary seed that contains anything beyond its directory.
 * No returned pointer owns storage; the firmware owner retains that storage. */
NTSTATUS CenFtabFind(const UCHAR *Image, SIZE_T ImageBytes,
    const CHAR Tag[4], ULONG *Offset, ULONG *Length);
NTSTATUS CenFtabSecondary(const UCHAR *Image, SIZE_T ImageBytes,
    ULONG *SeedOffset, ULONG *SeedBytes, ULONG *ArenaBytes);
