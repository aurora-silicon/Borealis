/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * MTP coprocessor (RTKit helper) bring-up for J714s under x1n1.
 *
 * Linux equivalent: drivers/soc/apple/rtkit-helper.c bound to the
 * "apple,t6050-mtp"/"apple,rtk-helper-asc4" node: write CPU_CONTROL.RUN,
 * run the RTKit handshake, answer shared-buffer requests from coherent DMA
 * memory mapped in dart-mtp (SPTM dart-id 3, SID 0) or from the firmware
 * SRAM window.  Here the RTKit transport is polled (no mailbox IRQ) and
 * every DMA mapping goes through the x1n1 paravirt DART hypercalls.
 */

#pragma once

#include <ntddk.h>

#include "AppleRtkitRuntimeCoreM5.h"
#include "AppleX1n1Iommu.h"

#define APPLE_MTP_COPROC_BUFFER_COUNT 4U
/* Polls per bounded RTKit wait. service() sleeps ~1 ms at PASSIVE_LEVEL. */
#define APPLE_MTP_COPROC_POLL_LIMIT   5000U

typedef struct _APPLE_MTP_COPROC {
    PUCHAR AscBase;            /* CPU control block (+0x44 CPU_CONTROL) */
    PUCHAR MboxBase;           /* ASC mailbox v4 block */
    PUCHAR SramBase;           /* optional firmware SRAM window (MMIO map) */
    PHYSICAL_ADDRESS SramPa;   /* bus address of that window */
    ULONG SramLength;
    PAPPLE_X1N1_DART Dart;

    struct ntasi_asc_transport Asc;
    struct ntasi_rtkit_runtime Rtkit;
    APPLE_X1N1_DMA_BUFFER Buffers[APPLE_MTP_COPROC_BUFFER_COUNT];
    UCHAR BufferEndpoints[APPLE_MTP_COPROC_BUFFER_COUNT];
    ULONG BufferCount;

    BOOLEAN Booted;
    BOOLEAN Crashed;
    int LastStatus;
    ULONG ServiceErrors;
    ULONG ApplicationMessages;
} APPLE_MTP_COPROC, *PAPPLE_MTP_COPROC;

/* PASSIVE_LEVEL. Dart must already be open. Bounded; never spins forever. */
NTSTATUS
AppleMtpCoprocBoot(
    PAPPLE_MTP_COPROC Coproc
    );

/* <= DISPATCH_LEVEL. Drains and answers pending RTKit system messages. */
void
AppleMtpCoprocService(
    PAPPLE_MTP_COPROC Coproc
    );

/* PASSIVE_LEVEL. Quiesces the IOP (bounded) and releases shared buffers. */
void
AppleMtpCoprocShutdown(
    PAPPLE_MTP_COPROC Coproc
    );
