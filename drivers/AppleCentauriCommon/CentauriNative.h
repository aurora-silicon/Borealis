/* SPDX-License-Identifier: MIT */
#pragma once
#include "Centauri.h"
#define CEN_NATIVE_VERSION 1u
#define CEN_NATIVE_PROFILE_27 0x32374230u
/* This software-child interface is distinct from the unimplemented legacy
 * direct-PCI provider. The PCI core retains BARs, MSI vectors and DMA mappings.
 * Notification executes at DISPATCH_LEVEL, must not wait, and may only signal
 * frontend work. Setting it to NULL synchronously detaches future callbacks.
 * The endpoint's DMA is not quiesced merely by detaching notifications. */
typedef VOID (*CEN_NATIVE_NOTIFY)(PVOID Context,ULONG Messages);
typedef struct _CEN_NATIVE_RESOURCES {
    PUCHAR Bar;
    SIZE_T BarLength;
    ULONG Function, ChipId, BoardId, FirmwareProfile;
} CEN_NATIVE_RESOURCES;
typedef struct _CEN_NATIVE_INTERFACE {
    INTERFACE Header;
    NTSTATUS (*Acquire)(PVOID Context,ULONG Function,PVOID *Lease,CEN_NATIVE_RESOURCES *Resources);
    BOOLEAN (*IsOnline)(PVOID Lease);
    NTSTATUS (*Allocate)(PVOID Lease,SIZE_T Length,CEN_DMA *Buffer);
    NTSTATUS (*Publish)(PVOID Lease,CEN_DMA *Buffer);
    NTSTATUS (*FreeUnpublished)(PVOID Lease,CEN_DMA *Buffer);
    NTSTATUS (*SetNotification)(PVOID Lease,PKEVENT Event,CEN_NATIVE_NOTIFY Notify,PVOID Context);
    /* Release succeeds only before publication and after all allocations have
     * been freed. A published lease remains quarantined until platform reset;
     * that is not a claim that runtime removal/resume is implemented. */
    NTSTATUS (*Release)(PVOID Lease);
} CEN_NATIVE_INTERFACE;
#define CEN_NATIVE_GUID_INIT {0x0a5e9264,0x1b50,0x48ab,{0x91,0xb0,0x62,0x38,0x09,0xca,0x51,0x0d}}
