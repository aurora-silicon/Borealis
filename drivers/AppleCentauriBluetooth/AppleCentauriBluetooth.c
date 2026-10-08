/* SPDX-License-Identifier: MIT */
#include "../AppleCentauriCommon/Centauri.h"
#include <bthxddi.h>
#include <bcrypt.h>
#include "CentauriBluetoothHci.h"
#include "CentauriBluetoothIoctl.h"

typedef struct _BT_RING {
    USHORT Id, Slots, Footer, Head, Post;
    ULONG Offset;
    BOOLEAN Receive;
} BT_RING;
typedef struct _BT_DEVICE {
    CEN_DEVICE Bus;
    CEN_SERVICE Service;
    CEN_BT_DIAGNOSTIC Diagnostic;
    WDFQUEUE Reads[2];
    WDFQUEUE IoQueue;
    CEN_FIFO Rx[2], Tx[3];
    BT_RING Rings[15];
    CEN_PACKET Scratch;
    UCHAR LinkType[4096];
    UCHAR Address[6];
    UCHAR ResetCompletion[6];
    BOOLEAN Ready, ChildAdded, Hrb, HrbPending, Negotiated, Initialized;
    volatile LONG Stopping;
} BT_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BT_DEVICE, BtGet)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BtAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BtPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BtRelease;
EVT_WDF_DEVICE_D0_ENTRY BtEnter;
EVT_WDF_DEVICE_D0_EXIT BtExit;
static BOOLEAN BtService(PVOID Context,ULONG Messages);
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtIoctl;

static VOID BtPost(BT_DEVICE *B, BT_RING *R, USHORT Value) {
    CenPublish(&B->Bus, 3, R->Id, Value);
    CenDoorbell(&B->Bus, 0x1000 + R->Id * 4, Value);
}
static PUCHAR BtDescriptor(BT_DEVICE *B, BT_RING *R, USHORT Slot) {
    return B->Bus.Window.Va + R->Offset + Slot * (16u + R->Footer);
}
static VOID BtFill(BT_DEVICE *B, BT_RING *R, USHORT Slot) {
    UCHAR *d = BtDescriptor(B, R, Slot);
    RtlZeroMemory(d, 16u + R->Footer);
    CenPut32(d, 1u | ((ULONG)R->Footer << 8)); CenPut16(d + 12, (USHORT)(Slot + 1));
}
static NTSTATUS BtOpenRings(BT_DEVICE *B) {
    static const USHORT ids[] = {1, 2, 4, 7, 8, 10, 3, 5, 6, 9, 11, 12, 13, 14, 15};
    static const USHORT slots[] = {5, 9, 17, 17, 9, 17, 9, 9, 5, 9, 9, 128, 17, 9, 9};
    static const USHORT footers[] = {260, 2592, 256, 260, 2592, 256, 724, 260, 1024, 724, 268, 1024, 260, 1304, 1304};
    UCHAR config[] = {9, 0, 0xff, 0xff};
    ULONG offset = 0x20000, i;
    NTSTATUS status = CenMessage(&B->Bus, config, sizeof(config));
    if (!NT_SUCCESS(status)) return status;
    for (i = 0; i < RTL_NUMBER_OF(ids); ++i) {
        UCHAR message[0x34] = {0};
        ULONG words = footers[i] / 4, shift = 0;
        USHORT j;
        BT_RING *r = &B->Rings[i];
        r->Id = ids[i]; r->Slots = slots[i]; r->Footer = footers[i];
        r->Receive = (r->Id >= 7 && r->Id <= 13) || r->Id == 15; r->Offset = offset;
        offset = (offset + r->Slots * (16u + r->Footer) + 0xfff) & ~0xfffu;
        if (offset > B->Bus.Window.Length) return STATUS_INSUFFICIENT_RESOURCES;
        while (words > 255 && !(words & 1) && shift < 4) { words >>= 1; ++shift; }
        if (words > 255) return STATUS_INVALID_PARAMETER;
        message[0] = 1; message[2] = (UCHAR)words; message[3] = (UCHAR)(shift << 4);
        CenPut16(message + 4, r->Id);
        CenPut64(message + 8, B->Bus.Window.DeviceAddress + r->Offset);
        CenPut64(message + 0x10, MAXUINT64);
        CenPut16(message + 0x18, r->Slots); CenPut16(message + 0x1a, 0xffff);
        CenPut16(message + 0x1c, r->Id); CenPut16(message + 0x1e, 0x40);
        status = CenMessage(&B->Bus, message, sizeof(message));
        if (!NT_SUCCESS(status)) return status;
        if (r->Receive) {
            for (j = 0; j + 1 < r->Slots; ++j) BtFill(B, r, j);
            r->Post = (USHORT)(r->Slots - 1); BtPost(B, r, r->Post);
        }
    }
    return STATUS_SUCCESS;
}

static BOOLEAN BtScanOpcode(USHORT Opcode) {
    return Opcode==0x0401 || Opcode==0x0402 || Opcode==0x200b ||
        Opcode==0x200c || Opcode==0x2041 || Opcode==0x2042;
}
static VOID BtNoteCommand(BT_DEVICE *B,USHORT Opcode) {
    B->Diagnostic.CommandsSent++;
    switch(Opcode) {
    case 0x0401:B->Diagnostic.InquiryCommands++;break;
    case 0x200b:B->Diagnostic.LeLegacyParamCommands++;break;
    case 0x200c:B->Diagnostic.LeLegacyEnableCommands++;break;
    case 0x2041:B->Diagnostic.LeExtParamCommands++;break;
    case 0x2042:B->Diagnostic.LeExtEnableCommands++;break;
    default:break;
    }
}
static NTSTATUS BtSend(BT_DEVICE *B, ULONG RingIndex, const UCHAR *Packet, ULONG Length) {
    BT_RING *r = &B->Rings[RingIndex];
    USHORT tail = CenIndex(&B->Bus, 1, r->Id);
    USHORT next = (USHORT)((r->Head + 1) % r->Slots);
    UCHAR *d;
    if (tail >= r->Slots) return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    if (next == tail) return STATUS_DEVICE_BUSY;
    if (!Length || Length > r->Footer) return STATUS_INVALID_BUFFER_SIZE;
    d = BtDescriptor(B, r, r->Head);
    RtlZeroMemory(d, 16u + r->Footer); RtlCopyMemory(d + 16, Packet, Length);
    if (RingIndex == 0 && CenGet16(Packet) == 0x0405 && B->Hrb) {
        if (Length != 16 || B->HrbPending) return STATUS_DEVICE_BUSY;
        CenPut16(d + 16, 0xff7b); d[18] = 15;
        d[19 + 9] = 0; d[19 + 12] = 0; Length = 18;
        B->HrbPending = TRUE;
    }
    CenPut32(d, 1u | (Length << 8)); CenPut16(d + 12, (USHORT)(r->Head + 1));
    if(RingIndex==0)BtNoteCommand(B,CenGet16(Packet));
    r->Head = next; BtPost(B, r, next); return STATUS_SUCCESS;
}

static VOID BtNormalizeEvent(BT_DEVICE *B, UCHAR *P, ULONG Length) {
    USHORT handle;
    if (Length == 6 && P[0] == 0x0f && CenGet16(P + 4) == 0xff7b && B->HrbPending) {
        CenPut16(P + 4, 0x0405); B->HrbPending = FALSE;
    }
    if (Length == 13 && P[0] == 3 && P[2] == 0) {
        handle = CenGet16(P + 3) & 0xfff;
        if (B->Hrb && (P[11] & 0xfe) == 0xf0) P[11] = 1;
        B->LinkType[handle] = P[11] == 1 ? 1 : 0;
    } else if (Length >= 6 && P[0] == 0x3e &&
        (P[2] == 1 || P[2] == 0x0a || P[2] == 0x29) && P[3] == 0) {
        B->LinkType[CenGet16(P + 4) & 0xfff] = 2;
    } else if (Length == 6 && P[0] == 5 && P[2] == 0) {
        B->LinkType[CenGet16(P + 3) & 0xfff] = 0;
    }
}
/* One copy into an available host FIFO slot, then normalize before publication.
 * Preserve the M2 ownership rule; never edit the device-visible RX descriptor.
 * Bus.Lock serializes link/diagnostic state, Q.Lock publishes the FIFO entry. */
static BOOLEAN BtEnqueueEvent(BT_DEVICE *B,const UCHAR *Packet,ULONG Length) {
    CEN_FIFO *q=&B->Rx[0];KIRQL irql;ULONG next;CEN_PACKET *slot;
    CEN_BT_REPORT_COUNTS reports;USHORT opcode=0;UCHAR completion=0;
    if(!Length || Length>CEN_MAX_PACKET)return FALSE;
    KeAcquireSpinLock(&q->Lock,&irql);next=(q->Write+1)%CEN_FIFO_COUNT;
    if(next==q->Read) {
        B->Diagnostic.FifoBackpressure++;
        KeReleaseSpinLock(&q->Lock,irql);return FALSE;
    }
    slot=&q->Packets[q->Write];slot->Length=Length;
    RtlCopyMemory(slot->Bytes,Packet,Length);
    BtNormalizeEvent(B,slot->Bytes,Length);
    reports=CenBtNormalizeScanReports(slot->Bytes,Length);
    B->Diagnostic.ExtendedReports+=reports.Reports;
    B->Diagnostic.PhyFixedReports+=reports.PhyFixed;
    B->Diagnostic.ScanResponseFixedReports+=reports.ScanResponseFixed;
    B->Diagnostic.TruncatedReportEvents+=reports.Truncated;
    if(Length>=6 && slot->Bytes[0]==0x0e) {
        opcode=CenGet16(slot->Bytes+3);completion=slot->Bytes[5];
    } else if(Length==6 && slot->Bytes[0]==0x0f) {
        opcode=CenGet16(slot->Bytes+4);completion=slot->Bytes[2];
    }
    if(BtScanOpcode(opcode)) {
        B->Diagnostic.ScanReplies++;B->Diagnostic.LastScanOpcode=opcode;
        B->Diagnostic.LastScanStatus=completion;
    }
    B->Diagnostic.EventsQueued++;q->Write=next;
    KeReleaseSpinLock(&q->Lock,irql);return TRUE;
}
static NTSTATUS BtReceive(BT_DEVICE *B) {
    ULONG i;
    if (!CenHealthy(&B->Bus)) return B->Bus.LastError;
    for (i = 3; i < RTL_NUMBER_OF(B->Rings); ++i) {
        BT_RING *r = &B->Rings[i];
        USHORT tail = CenIndex(&B->Bus, 1, r->Id);
        ULONG budget = r->Slots - 1;
        if (!r->Receive) continue;
        if (tail >= r->Slots) return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        while (r->Head != tail && budget--) {
            UCHAR *d = BtDescriptor(B, r, r->Head), *packet = d + 16;
            ULONG wire = CenGet32(d) >> 8, length, pos;
            if (wire > r->Footer) return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
            if (i == 3) {
                if (wire < 2 || wire != 2u + packet[1])
                    return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
                length = wire;
            } else if (i == 4 || i == 5) {
                if (wire < 4) return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
                length = 4u + CenGet16(packet + 2);
                if (length > wire) return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
                /* Trailing Airship records are outside the HCI ACL packet. */
                for (pos = length; pos < wire && packet[pos];) {
                    if (packet[pos] == 1) ++pos;
                    else if (packet[pos] == 2 && wire - pos >= 9) pos += 9;
                    else return CenFault(&B->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
                }
            } else length = wire;
            /* Never silently lose HCI credits/events on a full software FIFO. */
            if(i==3 && !BtEnqueueEvent(B,packet,length))break;
            if((i==4 || i==5) && !CenFifoPush(&B->Rx[1],packet,length))break;
            r->Head = (USHORT)((r->Head + 1) % r->Slots);
            BtFill(B, r, r->Post); r->Post = (USHORT)((r->Post + 1) % r->Slots);
            BtPost(B, r, r->Post);
        }
    }
    return STATUS_SUCCESS;
}

/* Native startup runs while servicing the stack's Reset. Internal completions
 * are consumed here; only the actual Reset completion is returned to BthMini. */
static NTSTATUS BtCommand(BT_DEVICE *B, USHORT Opcode, const UCHAR *Data,
                          UCHAR Length, UCHAR *Reply, ULONG *ReplyLength) {
    UCHAR command[258] = {0};
    UINT64 deadline = CenNow() + 2000;
    NTSTATUS status;
    CenPut16(command, Opcode); command[2] = Length;
    if (Length) RtlCopyMemory(command + 3, Data, Length);
    status = BtSend(B, 0, command, Length + 3u);
    RtlSecureZeroMemory(command, sizeof(command));
    if (!NT_SUCCESS(status)) return status;
    for(;;) {
        CenInterruptCheckpoint(&B->Bus);
        status = BtReceive(B); if (!NT_SUCCESS(status)) return status;
        while (CenFifoPeek(&B->Rx[0], &B->Scratch)) {
            UCHAR *p = B->Scratch.Bytes; ULONG size = B->Scratch.Length;
            if (size >= 6 && p[0] == 0x0e && CenGet16(p + 3) == Opcode) {
                status = p[5] ? STATUS_DEVICE_PROTOCOL_ERROR : STATUS_SUCCESS;
                if (Opcode == 0x0c03 && size != sizeof(B->ResetCompletion))
                    status = STATUS_DEVICE_PROTOCOL_ERROR;
                if (Opcode == 0x0c03 && size == sizeof(B->ResetCompletion))
                    RtlCopyMemory(B->ResetCompletion, p, sizeof(B->ResetCompletion));
                if (NT_SUCCESS(status) && ReplyLength) {
                    if (size - 6 > *ReplyLength) status = STATUS_BUFFER_TOO_SMALL;
                    else { if (Reply) RtlCopyMemory(Reply, p + 6, size - 6); *ReplyLength = size - 6; }
                }
                CenFifoPop(&B->Rx[0]); RtlSecureZeroMemory(&B->Scratch, sizeof(B->Scratch));
                return status;
            }
            /* No stack requests exist yet. Unexpected command responses fail
             * startup instead of being mistaken for success of our command. */
            CenFifoPop(&B->Rx[0]);
            if (p[0] == 0x0e || p[0] == 0x0f) return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if(CenNow()>=deadline)break;
        status=CenAwaitInterrupt(&B->Bus,deadline);
        if(!NT_SUCCESS(status) && status!=STATUS_IO_TIMEOUT)return CenFault(&B->Bus,status);
    }
    return CenFault(&B->Bus, STATUS_IO_TIMEOUT);
}
static NTSTATUS BtInitializeController(BT_DEVICE *B) {
    UCHAR ff[16], seed[24], features[4], awake[2] = {0};
    ULONG length = sizeof(features);
    NTSTATUS status;
    RtlFillMemory(ff, sizeof(ff), 0xff);
    status = BCryptGenRandom(NULL, seed, sizeof(seed), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!NT_SUCCESS(status)) return status;
    status = BtCommand(B, 0xfc06, B->Address, 6, NULL, NULL);
    if (NT_SUCCESS(status)) status = BtCommand(B, 0xff0b, ff, sizeof(ff), NULL, NULL);
    if (NT_SUCCESS(status)) status = BtCommand(B, 0xfe44, seed, sizeof(seed), NULL, NULL);
    RtlSecureZeroMemory(seed, sizeof(seed));
    if (NT_SUCCESS(status)) status = BtCommand(B, 0x0c03, NULL, 0, NULL, NULL);
    if (NT_SUCCESS(status)) status = BtCommand(B, 0xffa3, NULL, 0, features, &length);
    if (!NT_SUCCESS(status)) return status;
    if (length != 4 || !(CenGet32(features) & (1u << 9))) return STATUS_NOT_SUPPORTED;
    B->Hrb = TRUE;
    return BtCommand(B, 0xfda0, awake, sizeof(awake), NULL, NULL);
}

/* Match the working M2 transport's ownership rule: complete BthMini reads
 * after releasing the transport lock. Completion can synchronously reenter
 * the upper Bluetooth stack and submit more requests. The service worker is
 * the sole receive-FIFO consumer; Ioctl only queues and wakes that worker. */
static VOID BtServiceReads(BT_DEVICE *B, ULONG Type) {
    for (;;) {
        WDFREQUEST request;PBTHX_HCI_READ_WRITE_CONTEXT out;
        SIZE_T capacity,required;NTSTATUS status;
        WdfWaitLockAcquire(B->Bus.Lock,NULL);
        if(B->Stopping || !B->Ready || !CenFifoPeek(&B->Rx[Type],&B->Scratch) ||
           !NT_SUCCESS(WdfIoQueueRetrieveNextRequest(B->Reads[Type],&request))) {
            RtlSecureZeroMemory(&B->Scratch,sizeof(B->Scratch));
            WdfWaitLockRelease(B->Bus.Lock);return;
        }
        required=FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT,Data)+B->Scratch.Length;
        status=WdfRequestRetrieveOutputBuffer(request,required,(PVOID *)&out,&capacity);
        if(NT_SUCCESS(status)) {
            RtlZeroMemory(out,required);out->Type=(UCHAR)(Type?HciPacketAclData:HciPacketEvent);
            out->DataLen=B->Scratch.Length;RtlCopyMemory(out->Data,B->Scratch.Bytes,B->Scratch.Length);
            CenFifoPop(&B->Rx[Type]);
            if(!Type)B->Diagnostic.EventsDelivered++;
        }
        RtlSecureZeroMemory(&B->Scratch,sizeof(B->Scratch));
        WdfWaitLockRelease(B->Bus.Lock);
        WdfRequestCompleteWithInformation(request,status,required);
    }
}

static BOOLEAN BtService(PVOID Context,ULONG Messages) {
    BT_DEVICE *b=Context;
    UNREFERENCED_PARAMETER(Messages);
    ULONG i;
    if (InterlockedCompareExchange(&b->Stopping, 0, 0)) return FALSE;
    WdfWaitLockAcquire(b->Bus.Lock, NULL);
    if (b->Ready && NT_SUCCESS(BtReceive(b))) {
        for (i = 0; i < 3; ++i) {
            while (CenFifoPeek(&b->Tx[i], &b->Scratch)) {
                NTSTATUS s = BtSend(b, i, b->Scratch.Bytes, b->Scratch.Length);
                if (s == STATUS_DEVICE_BUSY) break;
                if (!NT_SUCCESS(s)) { CenFault(&b->Bus, s); break; }
                CenFifoPop(&b->Tx[i]);
            }
        }
    }
    if (b->Bus.Faulted) b->Ready = FALSE;
    WdfWaitLockRelease(b->Bus.Lock);
    if (!b->Ready) {
        WdfIoQueuePurge(b->Reads[0], NULL, NULL); WdfIoQueuePurge(b->Reads[1], NULL, NULL);
        return FALSE;
    }
    BtServiceReads(b,0);BtServiceReads(b,1);
    return TRUE;
}

VOID BtIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputLength,
             size_t InputLength, ULONG Code) {
    WDFDEVICE child = WdfIoQueueGetDevice(Queue);
    BT_DEVICE *b = BtGet(WdfPdoGetParent(child));
    PVOID input = NULL, output = NULL;
    SIZE_T inputSize = 0, outputSize = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;
    UNREFERENCED_PARAMETER(OutputLength); UNREFERENCED_PARAMETER(InputLength);
    if (WdfRequestGetRequestorMode(Request) != KernelMode) { WdfRequestComplete(Request, STATUS_ACCESS_DENIED); return; }
    if (InputLength) {
        status = WdfRequestRetrieveInputBuffer(Request, 1, &input, &inputSize);
        if (!NT_SUCCESS(status)) goto complete;
    }
    if (OutputLength) {
        status = WdfRequestRetrieveOutputBuffer(Request, 1, &output, &outputSize);
        if (!NT_SUCCESS(status)) goto complete;
    }
    switch (Code) {
    case IOCTL_BTHX_GET_VERSION:
        if (outputSize < sizeof(BTHX_VERSION)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        ((PBTHX_VERSION)output)->Version = BTHX_DDI_VERSION_1;
        information = sizeof(BTHX_VERSION); status = STATUS_SUCCESS; break;
    case IOCTL_BTHX_SET_VERSION:
        if (inputSize < sizeof(BTHX_VERSION)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        b->Negotiated = ((PBTHX_VERSION)input)->Version == BTHX_DDI_VERSION_1;
        status = b->Negotiated ? STATUS_SUCCESS : STATUS_REVISION_MISMATCH; break;
    case IOCTL_BTHX_QUERY_CAPABILITIES: {
        PBTHX_CAPABILITIES caps = output;
        if (outputSize < sizeof(*caps)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        RtlZeroMemory(caps, sizeof(*caps));
        /* Same BthMini contract as the working M2 transport. Ring storage
         * capacity is not the HCI packet ceiling (4-byte ACL header +1021).
         * Microsoft's transport interface requires the bypass/one-channel
         * declaration; this does not implement a SCO/audio data path. */
        caps->MaxAclTransferInSize = 1025;
        caps->ScoSupport = ScoSupportHCIBypass;caps->MaxScoChannels = 1;
        information = sizeof(*caps); status = STATUS_SUCCESS; break;
    }
    case IOCTL_BTHX_WRITE_HCI: {
        PBTHX_HCI_READ_WRITE_CONTEXT hci = input;
        ULONG index = 0, length, header = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
        if (inputSize < header || outputSize < sizeof(ULONG)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        length = hci->DataLen;
        if (length > inputSize - header) { status = STATUS_INVALID_BUFFER_SIZE; break; }
        if (hci->Type == HciPacketCommand) {
            if (length < 3 || length != 3u + hci->Data[2] || length > 258 ||
                CenGet16(hci->Data) == 0xff7b ||
                (CenGet16(hci->Data) == 0x0405 && length != 16)) {
                status = STATUS_INVALID_PARAMETER; break;
            }
        } else if (hci->Type != HciPacketAclData || length < 4 ||
            length != 4u + CenGet16(hci->Data + 2) || length > 2592) {
            status = STATUS_NOT_SUPPORTED; break;
        }
        WdfWaitLockAcquire(b->Bus.Lock, NULL);
        if (!b->Ready || !b->Negotiated || b->Stopping) status = STATUS_DEVICE_NOT_READY;
        else if (hci->Type == HciPacketCommand && CenGet16(hci->Data) == 0x0c03) {
            /* Repeated Reset is not a verified ring/connection teardown. */
            if (b->Initialized) status = STATUS_NOT_SUPPORTED;
            else {
                status = BtInitializeController(b);
                if (NT_SUCCESS(status)) {
                    b->Initialized = TRUE;
                    if (!CenFifoPush(&b->Rx[0], b->ResetCompletion, sizeof(b->ResetCompletion)))
                        status = CenFault(&b->Bus, STATUS_BUFFER_OVERFLOW);
                } else CenFault(&b->Bus, status);
            }
        }
        else if (!b->Initialized) status = STATUS_DEVICE_NOT_READY;
        else {
            status = STATUS_SUCCESS;
            if (hci->Type == HciPacketAclData) {
                UCHAR kind = b->LinkType[CenGet16(hci->Data) & 0xfff];
                index = kind == 2 ? 2 : 1;
                if (!kind || (kind == 2 && (length > 256 || (CenGet16(hci->Data) & 0x3000) == 0x3000)))
                    status = STATUS_NOT_SUPPORTED;
            }
            if (NT_SUCCESS(status) && !CenFifoPush(&b->Tx[index], hci->Data, length))
                status = STATUS_DEVICE_BUSY;
        }
        WdfWaitLockRelease(b->Bus.Lock);
        if (NT_SUCCESS(status)) { *(PULONG)output=length;information=sizeof(ULONG);CenServiceNotify(&b->Service,MAXULONG); }
        break;
    }
    case IOCTL_BTHX_READ_HCI: {
        ULONG type;
        if (inputSize < sizeof(UCHAR)) { status = STATUS_BUFFER_TOO_SMALL; break; }
        if (*(UCHAR *)input == HciPacketEvent) type = 0;
        else if (*(UCHAR *)input == HciPacketAclData) type = 1;
        else { status = STATUS_NOT_SUPPORTED; break; }
        WdfWaitLockAcquire(b->Bus.Lock, NULL);
        if (!b->Ready || !b->Negotiated || b->Stopping) status = STATUS_DEVICE_NOT_READY;
        else {
            status = WdfRequestForwardToIoQueue(Request, b->Reads[type]);
        }
        WdfWaitLockRelease(b->Bus.Lock);
        if (NT_SUCCESS(status)) {CenServiceNotify(&b->Service,MAXULONG);return;} /* Queue owns cancellation. */
        break;
    }
    default: status = STATUS_INVALID_DEVICE_REQUEST; break;
    }
complete:
    WdfRequestCompleteWithInformation(Request, status, information);
}

static NTSTATUS BtCreateChild(BT_DEVICE *B) {
    DECLARE_CONST_UNICODE_STRING(id, L"AURORAN1\\HCI");
    DECLARE_CONST_UNICODE_STRING(compatible, L"MS_BTHX_BTHMINI");
    DECLARE_CONST_UNICODE_STRING(instance, L"0");
    PWDFDEVICE_INIT init = WdfPdoInitAllocate(B->Bus.Device);
    WDFDEVICE child = NULL;
    WDF_IO_QUEUE_CONFIG queue;
    WDF_OBJECT_ATTRIBUTES attributes;
    NTSTATUS status; ULONG i;
    if (!init) return STATUS_INSUFFICIENT_RESOURCES;
    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BUS_EXTENDER);
    status = WdfPdoInitAssignDeviceID(init, &id); if (!NT_SUCCESS(status)) goto fail;
    status = WdfPdoInitAddHardwareID(init, &id); if (!NT_SUCCESS(status)) goto fail;
    status = WdfPdoInitAddCompatibleID(init, &compatible); if (!NT_SUCCESS(status)) goto fail;
    status = WdfPdoInitAssignInstanceID(init, &instance); if (!NT_SUCCESS(status)) goto fail;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes); attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&init, &attributes, &child); if (!NT_SUCCESS(status)) goto fail;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.PowerManaged = WdfFalse; queue.EvtIoDeviceControl = BtIoctl;
    queue.EvtIoInternalDeviceControl = BtIoctl;
    status = WdfIoQueueCreate(child, &queue, WDF_NO_OBJECT_ATTRIBUTES, &B->IoQueue);
    if (!NT_SUCCESS(status)) goto fail;
    for (i = 0; i < 2; ++i) {
        WDF_IO_QUEUE_CONFIG_INIT(&queue, WdfIoQueueDispatchManual); queue.PowerManaged = WdfFalse;
        status = WdfIoQueueCreate(child, &queue, WDF_NO_OBJECT_ATTRIBUTES, &B->Reads[i]);
        if (!NT_SUCCESS(status)) goto fail;
    }
    status = WdfFdoAddStaticChild(B->Bus.Device, child); if (!NT_SUCCESS(status)) goto fail;
    B->ChildAdded = TRUE; return STATUS_SUCCESS;
fail:
    if (init) WdfDeviceInitFree(init);
    if (child) WdfObjectDelete(child);
    B->IoQueue = NULL; B->Reads[0] = B->Reads[1] = NULL;
    return status;
}

NTSTATUS BtPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated) {
    DECLARE_CONST_UNICODE_STRING(addressName, L"BluetoothAddress");
    BT_DEVICE *b = BtGet(Device); NTSTATUS status;
    UNREFERENCED_PARAMETER(Raw);
    status = CenReadAddress(Device, &addressName, b->Address);
    if (!NT_SUCCESS(status)) return status; /* Stable identity required for bonds. */
    return CenPrepare(&b->Bus, Device, Translated, CEN_BETA);
}
NTSTATUS BtEnter(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous) {
    BT_DEVICE *b = BtGet(Device); NTSTATUS status;
    UNREFERENCED_PARAMETER(Previous);
    if (b->ChildAdded) return STATUS_NOT_SUPPORTED; /* Reinit/resume is unqualified. */
    WdfWaitLockAcquire(b->Bus.Lock, NULL);
    status = CenStart(&b->Bus);
    if (NT_SUCCESS(status)) status = BtOpenRings(b);
    b->Ready = NT_SUCCESS(status);
    WdfWaitLockRelease(b->Bus.Lock);
    if (!NT_SUCCESS(status)) return status;
    status = BtCreateChild(b); if (!NT_SUCCESS(status)) return status;
    InterlockedExchange(&b->Stopping, 0);
    return CenServiceStart(&b->Bus,&b->Service);
}
NTSTATUS BtExit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target) {
    BT_DEVICE *b = BtGet(Device); ULONG i; NTSTATUS status;
    UNREFERENCED_PARAMETER(Target);
    InterlockedExchange(&b->Stopping,1);CenServiceStop(&b->Bus,&b->Service);
    if (b->IoQueue) WdfIoQueueStopSynchronously(b->IoQueue);
    WdfWaitLockAcquire(b->Bus.Lock, NULL); b->Ready = FALSE; b->Negotiated = FALSE;
    status = CenStop(&b->Bus); WdfWaitLockRelease(b->Bus.Lock);
    for (i = 0; i < 2; ++i) { if (b->Reads[i]) WdfIoQueuePurgeSynchronously(b->Reads[i]); CenFifoClear(&b->Rx[i]); }
    for (i = 0; i < 3; ++i) CenFifoClear(&b->Tx[i]);
    return status;
}
NTSTATUS BtRelease(WDFDEVICE Device, WDFCMRESLIST Resources) {
    BT_DEVICE *b = BtGet(Device);
    ULONG i;
    UNREFERENCED_PARAMETER(Resources);
    InterlockedExchange(&b->Stopping,1);CenServiceStop(&b->Bus,&b->Service);
    if (b->IoQueue) WdfIoQueuePurgeSynchronously(b->IoQueue);
    for (i = 0; i < 2; ++i)
        if (b->Reads[i]) WdfIoQueuePurgeSynchronously(b->Reads[i]);
    return CenRelease(&b->Bus);
}
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BtDiagnosticIoctl;
VOID BtDiagnosticIoctl(WDFQUEUE Queue,WDFREQUEST Request,size_t Out,size_t In,ULONG Code) {
    BT_DEVICE *b=BtGet(WdfIoQueueGetDevice(Queue));CEN_BT_DIAGNOSTIC *out;
    NTSTATUS status=STATUS_INVALID_DEVICE_REQUEST;
    UNREFERENCED_PARAMETER(Out);UNREFERENCED_PARAMETER(In);
    if(Code==IOCTL_CEN_BT_DIAGNOSTIC) {
        status=WdfRequestRetrieveOutputBuffer(Request,sizeof(*out),(PVOID *)&out,NULL);
        if(NT_SUCCESS(status)) {
            if(!b->Bus.Lock)status=STATUS_DEVICE_NOT_READY;
            else {
                WdfWaitLockAcquire(b->Bus.Lock,NULL);*out=b->Diagnostic;
                out->Size=sizeof(*out);out->Version=1;out->Ready=b->Ready;
                out->Faulted=b->Bus.Faulted;out->LastStatus=(ULONG)b->Bus.LastError;
                WdfWaitLockRelease(b->Bus.Lock);
            }
        }
    }
    WdfRequestCompleteWithInformation(Request,status,NT_SUCCESS(status)?sizeof(*out):0);
}
NTSTATUS BtAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init) {
    WDFDEVICE device; WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    BT_DEVICE *b; ULONG i; NTSTATUS status;WDF_IO_QUEUE_CONFIG diagnosticQueue;
    DECLARE_CONST_UNICODE_STRING(name,L"\\Device\\AppleCentauriBluetooth");
    DECLARE_CONST_UNICODE_STRING(link,L"\\DosDevices\\AppleCentauriBluetooth");
    DECLARE_CONST_UNICODE_STRING(sddl,L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    UNREFERENCED_PARAMETER(Driver);
    status=WdfDeviceInitAssignName(Init,&name);if(!NT_SUCCESS(status))return status;
    status=WdfDeviceInitAssignSDDLString(Init,&sddl);if(!NT_SUCCESS(status))return status;
    WdfDeviceInitSetCharacteristics(Init,FILE_DEVICE_SECURE_OPEN,TRUE);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = BtPrepare; callbacks.EvtDeviceReleaseHardware = BtRelease;
    callbacks.EvtDeviceD0Entry = BtEnter; callbacks.EvtDeviceD0Exit = BtExit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, BT_DEVICE);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&Init, &attributes, &device); if (!NT_SUCCESS(status)) return status;
    b = BtGet(device); b->Stopping = 1;
    for (i = 0; i < 3; ++i) CenFifoInitialize(&b->Tx[i]);
    for (i = 0; i < 2; ++i) {
        CenFifoInitialize(&b->Rx[i]);
    }
    status=CenServiceCreate(device,&b->Service,BtService,b);if(!NT_SUCCESS(status))return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&diagnosticQueue,WdfIoQueueDispatchSequential);
    diagnosticQueue.PowerManaged=WdfTrue;diagnosticQueue.EvtIoDeviceControl=BtDiagnosticIoctl;
    status=WdfIoQueueCreate(device,&diagnosticQueue,WDF_NO_OBJECT_ATTRIBUTES,WDF_NO_HANDLE);
    if(!NT_SUCCESS(status))return status;
    return WdfDeviceCreateSymbolicLink(device,&link);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config; WDF_DRIVER_CONFIG_INIT(&config, BtAdd);
    return WdfDriverCreate(Driver, Registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
