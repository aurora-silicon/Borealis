/* SPDX-License-Identifier: MIT */
#include "Centauri.h"
#include "CentauriNative.h"
static const GUID NativeGuid=CEN_NATIVE_GUID_INIT;
typedef struct _CEN_NATIVE_CONTEXT { CEN_NATIVE_INTERFACE Interface; } CEN_NATIVE_CONTEXT;

const GUID GUID_CENTAURI_PLATFORM_INTERFACE =
    {0xcf29579d, 0x3b50, 0x4662, {0xa4, 0xb1, 0xc2, 0x76, 0x0c, 0xe8, 0x22, 0x61}};


USHORT CenGet16(const VOID *P) {
    const UCHAR *b = P; return (USHORT)(b[0] | ((USHORT)b[1] << 8));
}
ULONG CenGet32(const VOID *P) {
    const UCHAR *b = P;
    return b[0] | ((ULONG)b[1] << 8) | ((ULONG)b[2] << 16) | ((ULONG)b[3] << 24);
}
VOID CenPut16(VOID *P, USHORT V) {
    UCHAR *b = P; b[0] = (UCHAR)V; b[1] = (UCHAR)(V >> 8);
}
VOID CenPut32(VOID *P, ULONG V) {
    UCHAR *b = P; ULONG i; for (i = 0; i != 4; ++i) b[i] = (UCHAR)(V >> (i * 8));
}
VOID CenPut64(VOID *P, UINT64 V) {
    UCHAR *b = P; ULONG i; for (i = 0; i != 8; ++i) b[i] = (UCHAR)(V >> (i * 8));
}
VOID CenDelay(ULONG Ms) {
    LARGE_INTEGER interval; interval.QuadPart = -(LONGLONG)Ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}
UINT64 CenNow(VOID) { return KeQueryInterruptTime() / 10000; }

NTSTATUS CenFault(CEN_DEVICE *C, NTSTATUS Status) {
    if (!C->Faulted) C->LastError = Status;
    C->Faulted = TRUE; C->Running = FALSE;
    return Status;
}
static ULONG CenRead(CEN_DEVICE *C, ULONG Offset) {
    if (!C->Bar || Offset > C->BarLength || C->BarLength - Offset < 4) {
        CenFault(C, STATUS_DEVICE_CONFIGURATION_ERROR); return MAXULONG;
    }
    return READ_REGISTER_ULONG((PULONG)(C->Bar + Offset));
}
VOID CenDoorbell(CEN_DEVICE *C, ULONG Offset, ULONG Value) {
    if (!C->Bar || C->Faulted || Offset > C->BarLength || C->BarLength - Offset < 4) {
        CenFault(C, STATUS_DEVICE_CONFIGURATION_ERROR); return;
    }
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)(C->Bar + Offset), Value);
}
BOOLEAN CenHealthy(CEN_DEVICE *C) {
    if (C->Faulted || !C->Lease || !C->Native) return FALSE;
    if(!C->Native->Interface.IsOnline(C->Lease)) {CenFault(C,STATUS_DEVICE_NOT_READY);return FALSE;}
    if (CenRead(C, C->ExecRegister) != 2 ||
        (C->Running && CenRead(C, C->IpcRegister) != 2)) {
        CenFault(C, STATUS_DEVICE_HARDWARE_ERROR); return FALSE;
    }
    return TRUE;
}
VOID CenInterruptCheckpoint(CEN_DEVICE *C) { KeClearEvent(&C->InterruptEvent); }
NTSTATUS CenAwaitInterrupt(CEN_DEVICE *C,UINT64 DeadlineMs)
{
    UINT64 now=CenNow();LARGE_INTEGER timeout;NTSTATUS status;
    if(now>=DeadlineMs)return STATUS_IO_TIMEOUT;
    timeout.QuadPart=-(LONGLONG)(DeadlineMs-now)*10000;
    status=KeWaitForSingleObject(&C->InterruptEvent,Executive,KernelMode,FALSE,&timeout);
    return status==STATUS_TIMEOUT?STATUS_IO_TIMEOUT:status;
}
NTSTATUS CenSetInterruptCallback(CEN_DEVICE *C,VOID (*Notify)(PVOID,ULONG),PVOID Context)
{
    if(!C->Lease || !C->Native)return STATUS_DEVICE_NOT_READY;
    return C->Native->Interface.SetNotification(C->Lease,&C->InterruptEvent,Notify,Context);
}
VOID CenDetachInterrupts(CEN_DEVICE *C)
{
    if(C->Native && C->Lease)(VOID)C->Native->Interface.SetNotification(C->Lease,NULL,NULL,NULL);
}
static NTSTATUS CenWait(CEN_DEVICE *C,ULONG Offset,ULONG Expected)
{
    UINT64 deadline=CenNow()+2000;NTSTATUS status;
    for(;;) {
        CenInterruptCheckpoint(C);
        if(!CenHealthy(C))return C->LastError;
        if(CenRead(C,Offset)==Expected)return STATUS_SUCCESS;
        if(CenNow()>=deadline)return CenFault(C,STATUS_IO_TIMEOUT);
        status=CenAwaitInterrupt(C,deadline);
        if(!NT_SUCCESS(status) && status!=STATUS_IO_TIMEOUT)return CenFault(C,status);
    }
}
USHORT CenIndex(CEN_DEVICE *C, ULONG Array, USHORT Ring) {
    USHORT count, value;
    if (!C->Context.Va || Array > 3) {
        CenFault(C, STATUS_INVALID_PARAMETER); return MAXUSHORT;
    }
    count = (Array == 0 || Array == 2) ? C->CrCount : C->TrCount;
    if (Ring >= count) {
        CenFault(C, STATUS_INVALID_PARAMETER); return MAXUSHORT;
    }
    value = *(volatile USHORT *)(C->Context.Va + C->Index[Array] + Ring * 2);
    KeMemoryBarrier(); return value;
}
VOID CenPublish(CEN_DEVICE *C, ULONG Array, USHORT Ring, USHORT Value) {
    USHORT count = (Array == 0 || Array == 2) ? C->CrCount : C->TrCount;
    if (!C->Context.Va || (Array != 2 && Array != 3) || Ring >= count) {
        CenFault(C, STATUS_INVALID_PARAMETER); return;
    }
    KeMemoryBarrier();
    *(volatile USHORT *)(C->Context.Va + C->Index[Array] + Ring * 2) = Value;
}

/* DART requires 16-KiB device/physical alignment. Windows maps that storage
 * with 4-KiB virtual pages; its CPU VA need not share the physical low14 bits. */
static BOOLEAN CenDmaValid(CEN_DMA *B, SIZE_T Length) {
    return B->Va && B->Token && B->Length >= Length &&
        !((ULONG_PTR)B->Va & (PAGE_SIZE-1)) && !(B->DeviceAddress & 0x3fff) &&
        B->DeviceAddress <= MAXUINT64 - B->Length;
}

NTSTATUS CenPrepare(CEN_DEVICE *C,WDFDEVICE Device,WDFCMRESLIST Resources,ULONG Function)
{
    CEN_NATIVE_INTERFACE *p;CEN_NATIVE_RESOURCES resource;
    WDF_OBJECT_ATTRIBUTES attributes;NTSTATUS status;
    PAGED_CODE();UNREFERENCED_PARAMETER(Resources);
    if(Function!=CEN_ALPHA && Function!=CEN_BETA)return STATUS_INVALID_PARAMETER;
    if(C->Lease || C->Native)return STATUS_DEVICE_BUSY;
    RtlZeroMemory(C,sizeof(*C));C->Device=Device;C->Function=Function;
    KeInitializeEvent(&C->InterruptEvent,NotificationEvent,FALSE);
    C->Native=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*C->Native),CEN_TAG);
    if(!C->Native)return STATUS_INSUFFICIENT_RESOURCES;
    p=&C->Native->Interface;
    status=WdfFdoQueryForInterface(Device,&NativeGuid,(PINTERFACE)p,sizeof(*p),CEN_NATIVE_VERSION,NULL);
    if(!NT_SUCCESS(status))goto fail;
    C->InterfaceHeld=p->Header.InterfaceDereference!=NULL;
    if(p->Header.Size<sizeof(*p) || p->Header.Version!=CEN_NATIVE_VERSION || !C->InterfaceHeld ||
       !p->Acquire || !p->IsOnline || !p->Allocate || !p->Publish || !p->FreeUnpublished ||
       !p->SetNotification || !p->Release) {status=STATUS_REVISION_MISMATCH;goto fail;}
    status=p->Acquire(p->Header.Context,Function,&C->Lease,&resource);if(!NT_SUCCESS(status))goto fail;
    if(!C->Lease || resource.Function!=Function || !resource.Bar || resource.BarLength<0x1080 ||
       resource.FirmwareProfile!=CEN_NATIVE_PROFILE_27) {status=STATUS_REVISION_MISMATCH;goto fail;}
    C->Bar=resource.Bar;C->BarLength=resource.BarLength;
    C->ExecRegister=Function==CEN_ALPHA?8:0x18;C->IpcRegister=Function==CEN_ALPHA?0xc:0;
    C->ContextRegister=Function==CEN_ALPHA?0x10:4;C->ControlRegister=Function==CEN_ALPHA?0x1028:0x107c;
    C->Doorbell=Function==CEN_ALPHA?0x1004:0x1000;
    status=CenSetInterruptCallback(C,NULL,NULL);if(!NT_SUCCESS(status))goto fail;
    if(!CenHealthy(C) || CenRead(C,C->IpcRegister)!=0) {status=STATUS_DEVICE_NOT_READY;goto fail;}
    status=p->Allocate(C->Lease,Function==CEN_BETA?0x100000:0x10000,&C->Context);
    if(!NT_SUCCESS(status))goto fail;
    if(Function==CEN_BETA)C->Window=C->Context;
    else status=p->Allocate(C->Lease,0x2000000,&C->Window);
    if(!NT_SUCCESS(status))goto fail;
    if(!CenDmaValid(&C->Context,0x10000) || !CenDmaValid(&C->Window,Function==CEN_ALPHA?0x2000000:0x100000)) {
        status=STATUS_DEVICE_CONFIGURATION_ERROR;goto fail;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);attributes.ParentObject=Device;
    status=WdfWaitLockCreate(&attributes,&C->Lock);if(!NT_SUCCESS(status))goto fail;
    return STATUS_SUCCESS;
fail:
    C->LastError=status;(VOID)CenRelease(C);return status;
}

NTSTATUS CenStart(CEN_DEVICE *C) {
    UCHAR *h = C->Context.Va;
    UINT64 dma = C->Context.DeviceAddress;
    ULONG i;
    NTSTATUS status;
    PAGED_CODE();
    if (!h || C->Published || !CenHealthy(C)) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(h, C->Context.Length); RtlZeroMemory(C->Window.Va, C->Window.Length);
    C->TrCount = C->Function == CEN_ALPHA ? 192 : 22;
    C->CrCount = C->Function == CEN_ALPHA ? 234 : 1;
    C->Index[0] = 0x78;
    C->Index[1] = C->Index[0] + C->CrCount * 2;
    C->Index[2] = C->Index[1] + C->TrCount * 2;
    C->Index[3] = C->Index[2] + C->CrCount * 2;
    C->MainTr = 0x2000; C->MainCr = 0x2200; C->Messages = 0x4000;
    CenPut16(h, 0x300); CenPut16(h + 2, 0x68); CenPut64(h + 8, dma + 0x68);
    for (i = 0; i < 4; ++i) CenPut64(h + 0x10 + i * 8, dma + C->Index[i]);
    CenPut16(h + 0x30, C->CrCount); CenPut16(h + 0x32, C->TrCount);
    CenPut64(h + 0x34, dma + C->MainCr); CenPut64(h + 0x3c, dma + C->MainTr);
    CenPut16(h + 0x44, 16); CenPut16(h + 0x46, 16);
    if (C->Function == CEN_BETA) h[0x53] = 4;
    CenPut64(h + 0x58, C->Window.DeviceAddress + (C->Function == CEN_ALPHA ? 0x800000 : 0x10000));
    CenPut64(h + 0x60, C->Function == CEN_ALPHA ? 0x500000 : 0);
    i = C->Function == CEN_ALPHA ? 0x18 : 0xc;
    C->Published=TRUE;
    status=C->Native->Interface.Publish(C->Lease,&C->Context);
    if(NT_SUCCESS(status) && C->Window.Token!=C->Context.Token)
        status=C->Native->Interface.Publish(C->Lease,&C->Window);
    if(!NT_SUCCESS(status))return CenFault(C,status);
    CenDoorbell(C, i, (ULONG)C->Window.DeviceAddress);
    CenDoorbell(C, i + 4, (ULONG)(C->Window.DeviceAddress >> 32));
    CenDoorbell(C, i + 8, (ULONG)C->Window.Length);
    C->Published = TRUE;
    CenDoorbell(C, C->ControlRegister, 1);
    status = CenWait(C, C->IpcRegister, 1); if (!NT_SUCCESS(status)) return status;
    CenDoorbell(C, C->ContextRegister, (ULONG)dma);
    CenDoorbell(C, C->ContextRegister + 4, (ULONG)(dma >> 32));
    CenDoorbell(C, C->ControlRegister, 2);
    status = CenWait(C, C->IpcRegister, 2);
    if (NT_SUCCESS(status)) C->Running = TRUE;
    return status;
}

NTSTATUS CenMessage(CEN_DEVICE *C, const VOID *Message, USHORT Length) {
    USHORT slot = C->MainHead, next = (USHORT)((slot + 1) % 16), tag;
    ULONG stride = C->Function == CEN_BETA ? 32 : 16;
    UCHAR *d, *r;
    UINT64 deadline;
    PAGED_CODE();
    if (!Length || Length > 512 || !Message || !C->Running || !CenHealthy(C))
        return STATUS_INVALID_DEVICE_STATE;
    if (CenIndex(C, 1, 0) != slot || CenIndex(C, 0, 0) != slot)
        return CenFault(C, STATUS_DEVICE_PROTOCOL_ERROR);
    tag = (USHORT)(C->MainTag + 1);
    d = C->Context.Va + C->MainTr + slot * 16;
    r = C->Context.Va + C->MainCr + slot * stride;
    RtlZeroMemory(d, 16); RtlZeroMemory(r, stride);
    RtlZeroMemory(C->Context.Va + C->Messages + slot * 512, 512);
    RtlCopyMemory(C->Context.Va + C->Messages + slot * 512, Message, Length);
    CenPut32(d, 1u | ((ULONG)Length << 8));
    CenPut64(d + 4, C->Context.DeviceAddress + C->Messages + slot * 512);
    CenPut16(d + 12, tag);
    CenPublish(C, 3, 0, next);
    /* Match Linux centauri_wifi.c:alpha_message: after the first Alpha
     * submission, also publish the producer at index 8 before the doorbell.
     * Its firmware-side role is not independently decoded. Beta differs. */
    if (C->Function == CEN_ALPHA && C->MainTag) CenPublish(C, 3, 8, next);
    CenDoorbell(C, C->Doorbell, C->Function == CEN_BETA ? next : 1);
    deadline = CenNow() + 1500;
    for(;;) {
        NTSTATUS wait;
        CenInterruptCheckpoint(C);
        if(CenIndex(C,1,0)==next && CenIndex(C,0,0)==next)break;
        if(!CenHealthy(C))return C->LastError;
        if(CenNow()>=deadline)return CenFault(C,STATUS_IO_TIMEOUT);
        wait=CenAwaitInterrupt(C,deadline);
        if(!NT_SUCCESS(wait) && wait!=STATUS_IO_TIMEOUT)return CenFault(C,wait);
    }
    KeMemoryBarrier();
    if (CenGet16(r + 4) != tag || CenGet16(r + 6) != Length || CenGet32(r + 8))
        return CenFault(C, STATUS_DEVICE_PROTOCOL_ERROR);
    C->MainHead = next; C->MainTag = tag; CenPublish(C, 2, 0, next);
    return STATUS_SUCCESS;
}

NTSTATUS CenStop(CEN_DEVICE *C)
{
    PAGED_CODE();C->Running=FALSE;
    if(C->Lease && C->Native) {
        (VOID)C->Native->Interface.SetNotification(C->Lease,NULL,NULL,NULL);
        if(C->Published)return CenFault(C,STATUS_DEVICE_BUSY);
    }
    return STATUS_SUCCESS;
}
NTSTATUS CenRelease(CEN_DEVICE *C)
{
    NTSTATUS status=CenStop(C),next;
    /* Provider owns published allocations, BARs and the quarantined lease.
     * Detach every callback even when hardware quiescence is unavailable. */
    if(C->Lease && C->Native && !C->Published) {
        if(C->Window.Token && C->Window.Token!=C->Context.Token) {
            next=C->Native->Interface.FreeUnpublished(C->Lease,&C->Window);
            if(!NT_SUCCESS(next))status=next;
        }
        if(C->Context.Token) {
            next=C->Native->Interface.FreeUnpublished(C->Lease,&C->Context);
            if(!NT_SUCCESS(next))status=next;
        }
    }
    if(C->Lease && C->Native) {
        next=C->Native->Interface.Release(C->Lease);if(!NT_SUCCESS(next))status=next;
        C->Lease=NULL;
    }
    if(C->Native) {
        if(C->InterfaceHeld)C->Native->Interface.Header.InterfaceDereference(C->Native->Interface.Header.Context);
        ExFreePoolWithTag(C->Native,CEN_TAG);C->Native=NULL;C->InterfaceHeld=FALSE;
    }
    C->Bar=NULL;C->BarLength=0;
    if(C->Lock) {WdfObjectDelete(C->Lock);C->Lock=NULL;}
    return status;
}

VOID CenFifoInitialize(CEN_FIFO *Q) { RtlZeroMemory(Q, sizeof(*Q)); KeInitializeSpinLock(&Q->Lock); }
BOOLEAN CenFifoPush(CEN_FIFO *Q, const VOID *P, ULONG Length) {
    KIRQL irql; ULONG next; BOOLEAN ok = FALSE;
    if (!Length || Length > CEN_MAX_PACKET) return FALSE;
    KeAcquireSpinLock(&Q->Lock, &irql); next = (Q->Write + 1) % CEN_FIFO_COUNT;
    if (next != Q->Read) {
        Q->Packets[Q->Write].Length = Length;
        RtlCopyMemory(Q->Packets[Q->Write].Bytes, P, Length); Q->Write = next; ok = TRUE;
    }
    KeReleaseSpinLock(&Q->Lock, irql); return ok;
}
/* Each FIFO has exactly one consumer. Peek+Pop is one consumer transaction. */
BOOLEAN CenFifoPeek(CEN_FIFO *Q, CEN_PACKET *P) {
    KIRQL irql; BOOLEAN ok;
    KeAcquireSpinLock(&Q->Lock, &irql); ok = Q->Read != Q->Write;
    if (ok) RtlCopyMemory(P, &Q->Packets[Q->Read], sizeof(*P));
    KeReleaseSpinLock(&Q->Lock, irql); return ok;
}
VOID CenFifoPop(CEN_FIFO *Q) {
    KIRQL irql; KeAcquireSpinLock(&Q->Lock, &irql);
    if (Q->Read != Q->Write) {
        RtlSecureZeroMemory(&Q->Packets[Q->Read], sizeof(CEN_PACKET));
        Q->Read = (Q->Read + 1) % CEN_FIFO_COUNT;
    }
    KeReleaseSpinLock(&Q->Lock, irql);
}
VOID CenFifoClear(CEN_FIFO *Q) {
    KIRQL irql; KeAcquireSpinLock(&Q->Lock, &irql);
    RtlSecureZeroMemory(Q->Packets, sizeof(Q->Packets)); Q->Read = Q->Write = 0;
    KeReleaseSpinLock(&Q->Lock, irql);
}
NTSTATUS CenReadBinary(WDFDEVICE Device, PCUNICODE_STRING Name, PVOID Value, ULONG Length) {
    WDFKEY key; ULONG length, type; NTSTATUS status;
    status = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
        KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) return status;
    status = WdfRegistryQueryValue(key, Name, Length, Value, &length, &type);
    WdfRegistryClose(key);
    if (!NT_SUCCESS(status)) return status;
    return type == REG_BINARY && length == Length ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}
NTSTATUS CenReadAddress(WDFDEVICE Device, PCUNICODE_STRING Name, UCHAR Address[6]) {
    NTSTATUS status = CenReadBinary(Device, Name, Address, 6);
    if (!NT_SUCCESS(status)) return status;
    if (
        !(Address[0] | Address[1] | Address[2] | Address[3] | Address[4] | Address[5]) ||
        (Address[0] & Address[1] & Address[2] & Address[3] & Address[4] & Address[5]) == 0xff)
        return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}
