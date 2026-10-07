/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include "CentauriRom.h"
#include "CentauriRadio.h"
typedef struct _CEN_RUNTIME {
    CEN_DMA Secondary, Context, Messages, Working[3], CchiRx, CchiTx, DebugRx;
    ULONG WorkingBytes[3], MainHead, CchiTail, AlphaStage, BetaStage;
    ULONG SecondaryBytes, Attempted, Published, Phase, Stage, Ipc, Waits, Wakes;
    NTSTATUS Status;
    UINT64 Elapsed100ns;
} CEN_RUNTIME;
/* Caller holds the platform resource lifetime lock, with both radio functions
 * powered and their native MSI vectors installed. One attempt per cold boot. */
NTSTATUS CenRuntimeBoot(CEN_RUNTIME *Runtime,CEN_DART *Dart,CEN_ROM *Rom,
    PUCHAR Bar,BUS_INTERFACE_STANDARD *Bus,PKEVENT Event,CEN_RADIO_FUNCTION *Radio[2]);
