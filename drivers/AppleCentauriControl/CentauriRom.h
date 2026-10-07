/* SPDX-License-Identifier: MIT */
#pragma once
#include "CentauriDma.h"
typedef struct _CEN_ROM {
    CEN_DMA Image, Descriptor;
    SIZE_T ImageBytes;
    ULONG Attempted, Published, Stage, Response, Waits, Wakes;
    NTSTATUS Status;
    UINT64 Elapsed100ns;
    volatile LONG Waiting, Acknowledgement, TraceCount;
    struct { ULONG Source, Response, Stage; volatile LONG Valid; } Trace[16];
} CEN_ROM;
NTSTATUS CenRomBoot(CEN_ROM *Rom, CEN_DART *Dart, PUCHAR Bar,
                   BUS_INTERFACE_STANDARD *Bus, PKEVENT Event);
VOID CenRomInterrupt(CEN_ROM *Rom, PUCHAR Bar);
