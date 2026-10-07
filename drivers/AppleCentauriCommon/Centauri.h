/* SPDX-License-Identifier: MIT */
#pragma once
#include <ntddk.h>
#include <wdf.h>

/* Versioned, kernel-only contract with the N1 platform/Control owner.
 * DMA addresses belong to the endpoint's DART domain, never CPU physical
 * addresses. No implementation may substitute the Broadcom RID/SID constants.
 * See WINDOWS.md for the outstanding platform-provider integration. */
#define CEN_PLATFORM_VERSION 1
#define CEN_PROFILE_25G76 0x32354776u
#define CEN_TAG '1NeC'
#define CEN_ALPHA 1u
#define CEN_BETA 2u
#define CEN_MAX_PACKET 4096u
#define CEN_FIFO_COUNT 64u

typedef struct _CEN_DMA {
    PUCHAR Va;
    UINT64 DeviceAddress;
    SIZE_T Length;
    PVOID Token;
} CEN_DMA;

typedef struct _CEN_PLATFORM_INTERFACE {
    INTERFACE Header;
    ULONG ChipId;
    ULONG BoardId; /* 813 for J813; not an ADT register address. */
    ULONG FirmwareProfile;
    /* Acquire boots Control and supplies the function's memory-swap image.
     * It returns an exclusive lease with exec=2 and IPC=0, with no old DMA
     * context live. Control and its allocations stay pinned until all leases
     * are released. Prepare may return DEVICE_NOT_READY while Control boots. */
    NTSTATUS (*Acquire)(PVOID Context, WDFDEVICE Device, ULONG Function,
                        PVOID *Lease);
    /* Coherent or noncached CPU memory, mapped read/write for this function.
     * The platform owns allocations independently of the client's WDF tree. */
    NTSTATUS (*Allocate)(PVOID Lease, SIZE_T Length, SIZE_T Alignment,
                         CEN_DMA *Buffer);
    /* TRUE means this function can no longer issue or complete any DMA.
     * A failure MUST retain the lease and every mapping until platform reset. */
    BOOLEAN (*Quiesce)(PVOID Lease);
    VOID (*Free)(PVOID Lease, CEN_DMA *Buffer);
    VOID (*Release)(PVOID Lease);
} CEN_PLATFORM_INTERFACE;

/* New interface, deliberately distinct from AppleBcmCommon's v1 ABI. */
extern const GUID GUID_CENTAURI_PLATFORM_INTERFACE;

typedef struct _CEN_DEVICE {
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    PUCHAR Bar;
    SIZE_T BarLength;
    ULONG Function;
    struct _CEN_NATIVE_CONTEXT *Native;
    KEVENT InterruptEvent;
    PVOID Lease;
    CEN_DMA Context, Window;
    ULONG Index[4];
    USHORT TrCount, CrCount, MainHead, MainTag;
    ULONG MainTr, MainCr, Messages;
    ULONG ExecRegister, IpcRegister, ContextRegister, ControlRegister;
    ULONG Doorbell;
    BOOLEAN InterfaceHeld, Published, Faulted, Running;
    NTSTATUS LastError;
} CEN_DEVICE;

typedef struct _CEN_PACKET {
    ULONG Length;
    UCHAR Bytes[CEN_MAX_PACKET];
} CEN_PACKET;
typedef struct _CEN_FIFO {
    KSPIN_LOCK Lock;
    ULONG Read, Write;
    CEN_PACKET Packets[CEN_FIFO_COUNT];
} CEN_FIFO;

USHORT CenGet16(const VOID *Bytes);
ULONG CenGet32(const VOID *Bytes);
VOID CenPut16(VOID *Bytes, USHORT Value);
VOID CenPut32(VOID *Bytes, ULONG Value);
VOID CenPut64(VOID *Bytes, UINT64 Value);
NTSTATUS CenPrepare(CEN_DEVICE *C, WDFDEVICE Device,
                    WDFCMRESLIST Resources, ULONG Function);
NTSTATUS CenStart(CEN_DEVICE *C);
NTSTATUS CenStop(CEN_DEVICE *C);
NTSTATUS CenRelease(CEN_DEVICE *C);
NTSTATUS CenFault(CEN_DEVICE *C, NTSTATUS Status);
BOOLEAN CenHealthy(CEN_DEVICE *C);
USHORT CenIndex(CEN_DEVICE *C, ULONG Array, USHORT Ring);
VOID CenPublish(CEN_DEVICE *C, ULONG Array, USHORT Ring, USHORT Value);
VOID CenDoorbell(CEN_DEVICE *C, ULONG Register, ULONG Value);
NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *Message, USHORT Length);
VOID CenDelay(ULONG Milliseconds);
UINT64 CenNow(VOID);
VOID CenInterruptCheckpoint(CEN_DEVICE *C);
NTSTATUS CenAwaitInterrupt(CEN_DEVICE *C,UINT64 DeadlineMs);
NTSTATUS CenSetInterruptCallback(CEN_DEVICE *C,VOID (*Notify)(PVOID,ULONG),PVOID Context);
VOID CenFifoInitialize(CEN_FIFO *Q);
BOOLEAN CenFifoPush(CEN_FIFO *Q, const VOID *Packet, ULONG Length);
BOOLEAN CenFifoPeek(CEN_FIFO *Q, CEN_PACKET *Packet);
VOID CenFifoPop(CEN_FIFO *Q);
VOID CenFifoClear(CEN_FIFO *Q);
NTSTATUS CenReadAddress(WDFDEVICE Device, PCUNICODE_STRING Name, UCHAR Address[6]);
NTSTATUS CenReadBinary(WDFDEVICE Device, PCUNICODE_STRING Name, PVOID Value, ULONG Length);

/* IRQ callbacks only schedule this coalesced passive service; there is no
 * periodic timer. Stop synchronizes enqueues before flushing callbacks. */
typedef BOOLEAN (*CEN_SERVICE_PROCESS)(PVOID Context,ULONG Messages);
typedef struct _CEN_SERVICE {
    WDFWORKITEM Work;
    KSPIN_LOCK Lock;
    BOOLEAN Stopping, Queued;
    ULONG Pending;
    CEN_SERVICE_PROCESS Process;
    PVOID Context;
} CEN_SERVICE;
VOID CenDetachInterrupts(CEN_DEVICE *C);
NTSTATUS CenServiceCreate(WDFDEVICE Device,CEN_SERVICE *Service,CEN_SERVICE_PROCESS Process,PVOID Context);
NTSTATUS CenServiceStart(CEN_DEVICE *Bus,CEN_SERVICE *Service);
VOID CenServiceNotify(PVOID Context,ULONG Messages);
VOID CenServiceStop(CEN_DEVICE *Bus,CEN_SERVICE *Service);
