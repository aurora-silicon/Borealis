/* SPDX-License-Identifier: MIT */
#include "CentauriWifi.h"

/* These locations are inside the function-owned 16-MiB DMA window. The
 * interval [8 MiB,13 MiB) belongs exclusively to firmware scratch memory. */
#define WIFI_TX_DATA 0xd00000u
#define WIFI_RX_DATA 0xe00000u
static const USHORT ControlSlots[5] = {0, 64, 192, 96, 192};
static const ULONG ControlBuffers[5] = {0, 0x600000, 0x640000, 0x6c0000, 0x700000};
C_ASSERT(WIFI_TX_DATA >= 0x800000 + 0x500000);
C_ASSERT(WIFI_TX_DATA + 128 * 2048 <= WIFI_RX_DATA);
C_ASSERT(WIFI_RX_DATA + 127 * 4096 <= 0x1000000);

static ULONG ControlTr(ULONG Ring) { return 0x400000 + (Ring - 1) * 0x20000; }
static VOID WifiPostControl(WIFI_DEVICE *W, USHORT Ring, USHORT Slot) {
    UCHAR *d = W->Bus.Window.Va + ControlTr(Ring) + Slot * 16;
    ULONG offset = ControlBuffers[Ring] + Slot * 2048;
    RtlZeroMemory(d, 16); RtlZeroMemory(W->Bus.Window.Va + offset, 2048);
    CenPut32(d, 1u | (2048u << 8));
    CenPut64(d + 4, W->Bus.Window.DeviceAddress + offset);
    CenPut16(d + 12, (USHORT)(Slot + 1));
}
static NTSTATUS WifiControlPair(WIFI_DEVICE *W, USHORT Id) {
    UCHAR cr[0x2c] = {0}, tr[0x34] = {0}; NTSTATUS status;
    cr[0] = 2; CenPut16(cr + 4, Id); CenPut16(cr + 6, Id);
    CenPut64(cr + 8, W->Bus.Window.DeviceAddress + 0x100000 + (Id - 1) * 0x20000);
    CenPut16(cr + 0x10, 1024); CenPut16(cr + 0x12, 0xffff);
    status = CenMessage(&W->Bus, cr, sizeof(cr)); if (!NT_SUCCESS(status)) return status;
    tr[0] = 1; CenPut16(tr + 4, Id); CenPut16(tr + 6, Id);
    CenPut64(tr + 8, W->Bus.Window.DeviceAddress + ControlTr(Id));
    CenPut64(tr + 0x10, MAXUINT64); CenPut16(tr + 0x18, ControlSlots[Id]);
    CenPut16(tr + 0x1a, Id); CenPut16(tr + 0x1c, Id);
    CenPut16(tr + 0x1e, 0x40); CenPut16(tr + 0x24, 2);
    return CenMessage(&W->Bus, tr, sizeof(tr));
}

static NTSTATUS WifiDataRing(WIFI_DEVICE *W, BOOLEAN Transfer, USHORT Id,
    USHORT Vector, ULONG Offset, USHORT Slots, USHORT Completion, USHORT Doorbell, USHORT Irq) {
    UCHAR m[0x34 + 10] = {0};
    m[0] = Transfer ? 1 : 2; m[2] = Transfer && Id == 12 ? 0 : 4;
    CenPut16(m + 4, Id); CenPut16(m + 6, Vector);
    CenPut64(m + 8, W->Bus.Window.DeviceAddress + Offset);
    if (Transfer) {
        CenPut64(m + 0x10, MAXUINT64); CenPut16(m + 0x18, Slots);
        CenPut16(m + 0x1a, Completion); CenPut16(m + 0x1c, Doorbell);
        CenPut16(m + 0x1e, Id == 12 ? 0x220 : 0);
        CenPut32(m + 0x20, 16); CenPut16(m + 0x24, Irq);
    } else {
        CenPut16(m + 0x10, Slots); CenPut16(m + 0x12, Completion);
        CenPut16(m + 0x14, Doorbell); CenPut32(m + 0x18, 1);
        CenPut16(m + 0x1c, Irq);
    }
    /* Ten-byte WLAN clientdata extension is mandatory even when all zero.
     * Normal TR25 uses this neutral configuration, not the broadcast probe. */
    return CenMessage(&W->Bus, m, (USHORT)((Transfer ? 0x34 : 0x2c) + 10));
}
static VOID WifiPostData(WIFI_DEVICE *W, USHORT Slot, USHORT Cookie) {
    UCHAR *d = W->Bus.Window.Va + 0x520000 + Slot * 16;
    RtlZeroMemory(d, 16); CenPut32(d, 1u | (4096u << 8));
    CenPut64(d + 4, W->Bus.Window.DeviceAddress + WIFI_RX_DATA + (Cookie - 1) * 4096);
    CenPut16(d + 12, Cookie);
}
static NTSTATUS WifiDataStart(WIFI_DEVICE *W) {
    USHORT i; NTSTATUS s;
    s = WifiDataRing(W, FALSE, 76, 192, 0x200000, 2048, 0xffff, 18, 3);
    if (NT_SUCCESS(s)) s = WifiDataRing(W, TRUE, 24, 24, 0x500000, 128, 76, 18, 3);
    if (NT_SUCCESS(s)) s = WifiDataRing(W, FALSE, 15, 207, 0x240000, 128, 12, 11, 8);
    if (NT_SUCCESS(s)) s = WifiDataRing(W, TRUE, 12, 12, 0x520000, 128, 12, 11, 8);
    if (!NT_SUCCESS(s)) return s;
    for (i = 0; i < 127; ++i) WifiPostData(W, i, (USHORT)(i + 1));
    CenPublish(&W->Bus, 3, 12, 127); CenDoorbell(&W->Bus, 0x1050, 1);
    W->DataReady = TRUE; return STATUS_SUCCESS;
}

/* Parse only bounded beacon IEs, never the vendor frame-length field that
 * includes a stripped FCS on the measured firmware. */
static VOID WifiBeacon(WIFI_DEVICE *W, const UCHAR *Payload, ULONG Size) {
    CEN_WIFI_BSS bss; const UCHAR *frame, *ie; ULONG frameSize, pos, i;
    BOOLEAN psk = FALSE, ccmp = FALSE;
    if (Size < 0x60 + 36) return;
    frame = Payload + 0x60; frameSize = Size - 0x60;
    if ((CenGet16(frame) & 0xfc) != 0x80 && (CenGet16(frame) & 0xfc) != 0x50) return;
    RtlZeroMemory(&bss, sizeof(bss)); RtlCopyMemory(bss.Bssid, frame + 16, 6);
    bss.Rssi = (CHAR)Payload[0x16] > (CHAR)Payload[0x17] ? (CHAR)Payload[0x16] : (CHAR)Payload[0x17];
    for (pos = 36; pos + 2 <= frameSize;) {
        ULONG size = frame[pos + 1]; ie = frame + pos + 2;
        if (size > frameSize - pos - 2) return;
        if (frame[pos] == 0 && size <= 32) {
            bss.SsidLength = (UCHAR)size; RtlCopyMemory(bss.Ssid, ie, size);
        } else if ((frame[pos] == 3 || frame[pos] == 61) && size) bss.Channel = ie[0];
        else if (frame[pos] == 48 && size >= 8 && CenGet16(ie) == 1) {
            ULONG n, q = 8; USHORT count = CenGet16(ie + 6);
            /* Group cipher CCMP, then a bounded pairwise list and AKM list. */
            if (CenGet32(ie + 2) != 0x04ac0f00u || count > (size - q) / 4) goto next;
            for (n = 0; n < count; ++n, q += 4) if (CenGet32(ie + q) == 0x04ac0f00u) ccmp = TRUE;
            if (size - q < 2) goto next;
            count = CenGet16(ie + q); q += 2;
            if (count > (size - q) / 4) goto next;
            for (n = 0; n < count; ++n, q += 4) if (CenGet32(ie + q) == 0x02ac0f00u) psk = TRUE;
            if (size - q >= 2) bss.RsnCapabilities = CenGet16(ie + q);
        }
next:
        pos += size + 2;
    }
    if (!bss.Channel) return;
    bss.Band = bss.Channel <= 14 ? 0 : 1; bss.Wpa2Ccmp = psk && ccmp;
    for (i = 0; i < W->Scan.Count; ++i)
        if (RtlCompareMemory(W->Scan.Entries[i].Bssid, bss.Bssid, 6) == 6) break;
    if (i == CEN_BSS_LIMIT) return;
    W->Scan.Entries[i] = bss; if (i == W->Scan.Count) ++W->Scan.Count;
}

static NTSTATUS WifiControlDrain(WIFI_DEVICE *W) {
    USHORT ring, vector;
    for (ring = 2; ring <= 4; ++ring) {
        ULONG budget = ControlSlots[ring] - 1;
        while (budget--) {
            USHORT slot = W->RxNext[ring], length, status;
            UCHAR *d = W->Bus.Window.Va + ControlTr(ring) + slot * 16;
            UCHAR *p = W->Bus.Window.Va + ControlBuffers[ring] + slot * 2048;
            ULONG command;
            if (!(*(volatile UCHAR *)(d + 15) & 4)) break;
            KeMemoryBarrier(); length = CenGet16(p + 0x10);
            if (length < 24 || length > 2048) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
            command = CenGet32(p + 0x14) & ~(1u << 30); status = CenGet16(p + 0xe);
            if (ring == 4) WifiBeacon(W, p + 24, length - 24);
            else if (command & 0x80000000u) {
                switch (command) {
                case 0x80000030: ++W->ChannelsSeen; break;
                case 0x80000005: ++W->ScansDone; break;
                case 0x80000000: W->ConnectDone = TRUE; W->ConnectStatus = status; break;
                case 0x80000003: case 0x80000004: W->DisconnectDone = TRUE; WifiLink(W, FALSE); break;
                default: break;
                }
            } else {
                W->ReplyValid = TRUE; W->ReplySequence = CenGet16(p + 0x12);
                W->ReplyCommand = command; W->ReplyStatus = status;
            }
            W->RxNext[ring] = (USHORT)((slot + 1) % ControlSlots[ring]);
            WifiPostControl(W, ring, W->RxPost[ring]);
            W->RxPost[ring] = (USHORT)((W->RxPost[ring] + 1) % ControlSlots[ring]);
            CenPublish(&W->Bus, 3, ring, W->RxPost[ring]);
        }
    }
    /* Main completions belong exclusively to CenMessage, not this drain. */
    for (vector = 1; vector <= 4; ++vector) {
        USHORT head = CenIndex(&W->Bus, 0, vector);
        if (head >= 1024) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        CenPublish(&W->Bus, 2, vector, head);
    }
    CenDoorbell(&W->Bus, 0x1004, 1); return STATUS_SUCCESS;
}
static NTSTATUS WifiCommand(WIFI_DEVICE *W, ULONG Id, const VOID *Payload, USHORT Size) {
    USHORT slot = W->CommandHead, next = (USHORT)((slot + 1) % 64), sequence;
    UCHAR *p, *d; NTSTATUS status; UINT64 deadline;
    if (Size > 2024 || (Size && !Payload)) return STATUS_INVALID_PARAMETER;
    if (CenIndex(&W->Bus, 1, 1) >= 64) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    if (next == CenIndex(&W->Bus, 1, 1)) return STATUS_DEVICE_BUSY;
    sequence = ++W->Sequence;
    p = W->Bus.Window.Va + ControlBuffers[1] + slot * 2048;
    d = W->Bus.Window.Va + ControlTr(1) + slot * 16;
    RtlZeroMemory(p, 2048); RtlZeroMemory(d, 16);
    CenPut16(p + 0x10, (USHORT)(Size + 24)); CenPut16(p + 0x12, sequence); CenPut32(p + 0x14, Id);
    if (Size) RtlCopyMemory(p + 24, Payload, Size);
    CenPut32(d, 1u | ((Size + 24u) << 8));
    CenPut64(d + 4, W->Bus.Window.DeviceAddress + ControlBuffers[1] + slot * 2048);
    CenPut16(d + 12, (USHORT)(slot + 1));
    W->ReplyValid = FALSE; W->CommandHead = next;
    CenPublish(&W->Bus, 3, 1, next); CenDoorbell(&W->Bus, 0x1004, 1);
    deadline = CenNow() + 1500;
    do {
        if (!CenHealthy(&W->Bus)) return W->Bus.LastError;
        status = WifiPoll(W); if (!NT_SUCCESS(status)) return status;
        if (W->ReplyValid && W->ReplyCommand == Id && W->ReplySequence == sequence)
            return W->ReplyStatus ? STATUS_DEVICE_PROTOCOL_ERROR : STATUS_SUCCESS;
        CenDelay(1);
    } while (CenNow() < deadline);
    /* An ambiguous timeout poisons this session; no slot or credential buffer
     * may be reused until the platform owner has stopped DMA. */
    return CenFault(&W->Bus, STATUS_IO_TIMEOUT);
}

static NTSTATUS WifiDataDrain(WIFI_DEVICE *W) {
    USHORT head, tail, post; ULONG budget;
    if (!W->DataReady) return STATUS_SUCCESS;
    head = CenIndex(&W->Bus, 0, 207); tail = CenIndex(&W->Bus, 2, 207); post = CenIndex(&W->Bus, 3, 12);
    if (head >= 128 || tail >= 128 || post >= 128) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    budget = 127;
    while (tail != head && budget--) {
        UCHAR *d = W->Bus.Window.Va + 0x240000 + tail * 32;
        USHORT cookie = CenGet16(d + 4), length = CenGet16(d + 6), next = (USHORT)((post + 1) % 128);
        ULONG footer = CenGet32(d + 12), padding = (footer >> 12) & 15;
        UCHAR *packet;
        if ((CenGet32(d) >> 16) != 12 || !cookie || cookie > 127 || length > 4096 || CenGet32(d + 8))
            return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        if (next == CenIndex(&W->Bus, 1, 12)) break;
        packet = W->Bus.Window.Va + WIFI_RX_DATA + (cookie - 1) * 4096;
        if (W->Connected && !(footer & (1u << 24)) && length >= padding + 14 &&
            CenFifoPush(&W->Rx, packet + padding, length - padding)) { /* Queued for NetAdapterCx. */ }
        else InterlockedIncrement((volatile LONG *)&W->RxDropped);
        WifiPostData(W, post, cookie); post = next; tail = (USHORT)((tail + 1) % 128);
    }
    CenPublish(&W->Bus, 2, 207, tail); CenPublish(&W->Bus, 3, 12, post);
    CenDoorbell(&W->Bus, 0x1050, 1);
    head = CenIndex(&W->Bus, 0, 192); tail = CenIndex(&W->Bus, 2, 192);
    if (head >= 2048 || tail >= 2048) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    budget = 256;
    while (tail != head && budget--) {
        UCHAR *d = W->Bus.Window.Va + 0x200000 + tail * 32;
        USHORT ring = (USHORT)(CenGet32(d) >> 16);
        if (ring == 25) {
            USHORT cookie = CenGet16(d + 4), count = CenGet16(d + 9);
            ULONG first, i;
            if (!cookie || cookie > 128 || !count || count >= 128 || !(d[1] & 1))
                return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
            first = (cookie + 128u - count) % 128;
            for (i = 0; i < count; ++i)
                if (!W->TxBusy[(first + i) % 128]) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
            for (i = 0; i < count; ++i) {
                W->TxBusy[(first + i) % 128] = FALSE; ++W->TxCompleted;
                if (d[12] != 0 && d[12] != 0x83) ++W->TxFailed;
            }
        } else if (ring != 24) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        tail = (USHORT)((tail + 1) % 2048);
    }
    CenPublish(&W->Bus, 2, 192, tail); CenDoorbell(&W->Bus, 0x1030, 1);
    if (!W->Connected || W->Stopping || !W->TxActive) return STATUS_SUCCESS;
    post = CenIndex(&W->Bus, 3, 25);
    if (post >= 128) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
    budget = 127;
    while (budget--) {
        USHORT next = (USHORT)((post + 1) % 128), consumed = CenIndex(&W->Bus, 1, 25);
        ULONG offset = WIFI_TX_DATA + post * 2048;
        UCHAR *d = W->Bus.Window.Va + 0x540000 + post * 32;
        if (consumed >= 128) return CenFault(&W->Bus, STATUS_DEVICE_PROTOCOL_ERROR);
        if (W->TxBusy[post] || next == consumed || !CenFifoPeek(&W->Tx, &W->Scratch)) break;
        if (W->Scratch.Length < 14 || W->Scratch.Length > 2048) {
            CenFifoPop(&W->Tx); ++W->TxFailed; continue;
        }
        RtlCopyMemory(W->Bus.Window.Va + offset, W->Scratch.Bytes, W->Scratch.Length);
        RtlZeroMemory(d, 32); CenPut32(d, 3u | (W->Scratch.Length << 8));
        CenPut64(d + 4, W->Bus.Window.DeviceAddress + offset); CenPut16(d + 12, (USHORT)(post + 1));
        /* Linux DHCP crossover: native prepare value 4 is indispensable. */
        CenPut64(d + 16, (6ULL << 27) | (4ULL << 15)); CenPut64(d + 24, 2000000);
        W->TxBusy[post] = TRUE; W->TxLength[post] = (USHORT)W->Scratch.Length;
        ++W->TxSubmitted; CenFifoPop(&W->Tx); post = next;
    }
    CenPublish(&W->Bus, 3, 25, post); CenDoorbell(&W->Bus, 0x1030, 1);
    return STATUS_SUCCESS;
}
NTSTATUS WifiPoll(WIFI_DEVICE *W) {
    NTSTATUS status;
    if (!CenHealthy(&W->Bus)) return W->Bus.LastError;
    status = WifiControlDrain(W);
    return NT_SUCCESS(status) ? WifiDataDrain(W) : status;
}

NTSTATUS WifiRadioStart(WIFI_DEVICE *W) {
    UCHAR start[27] = {0, 0x0b, 0, 0, 0};
    USHORT ring, slot; NTSTATUS s;
    W->Scan.Version = CEN_WIFI_ABI;
    for (ring = 1; ring <= 4; ++ring) {
        s = WifiControlPair(W, ring); if (!NT_SUCCESS(s)) return s;
        if (ring > 1) {
            for (slot = 0; slot + 1 < ControlSlots[ring]; ++slot) WifiPostControl(W, ring, slot);
            W->RxPost[ring] = (USHORT)(ControlSlots[ring] - 1);
            CenPublish(&W->Bus, 3, ring, W->RxPost[ring]);
        }
    }
    CenDoorbell(&W->Bus, 0x1004, 1); CenDelay(400);
    s = WifiCommand(W, 0, NULL, 0);
    if (NT_SUCCESS(s)) s = WifiCommand(W, 1, W->Address, 6);
    CenPut16(start + 5, 385); CenPut16(start + 7, 18);
    for (slot = 0; slot < 3; ++slot) RtlCopyMemory(start + 9 + slot * 6, W->Address, 6);
    if (NT_SUCCESS(s)) s = WifiCommand(W, 2, start, sizeof(start));
    if (NT_SUCCESS(s)) s = WifiCommand(W, 9, W->Country, sizeof(W->Country));
    if (NT_SUCCESS(s)) { CenDelay(1000); s = WifiDataStart(W); }
    return s;
}
NTSTATUS WifiScan(WIFI_DEVICE *W) {
    UCHAR scan[14] = {1, 0, 0, 0x80, 0, 2, 0, 0x10, 110, 0, 110, 0, 0, 0};
    ULONG chunk; NTSTATUS status = STATUS_SUCCESS;
    if (!W->Ready || W->Connected || W->UsedSession) return STATUS_INVALID_DEVICE_STATE;
    W->Scan.Count = 0;
    for (chunk = 0; chunk < 3; ++chunk) {
        ULONG channels = W->ChannelsSeen, done = W->ScansDone;
        BOOLEAN stopped = FALSE; UINT64 deadline;
        scan[0] = (UCHAR)(chunk + 1); status = WifiCommand(W, 65551, scan, sizeof(scan));
        if (!NT_SUCCESS(status)) return status;
        deadline = CenNow() + 8000;
        do {
            if (W->Stopping) return STATUS_CANCELLED;
            status = WifiPoll(W); if (!NT_SUCCESS(status)) return status;
            if (!stopped && W->ChannelsSeen - channels >= 8) {
                status = WifiCommand(W, 65537, NULL, 0); if (!NT_SUCCESS(status)) return status;
                stopped = TRUE;
            }
            if (W->ScansDone != done) break;
            CenDelay(1);
        } while (CenNow() < deadline);
        if (W->ScansDone == done) {
            (VOID)WifiCommand(W, 65537, NULL, 0);
            return CenFault(&W->Bus, STATUS_IO_TIMEOUT);
        }
    }
    return status;
}

static BOOLEAN WifiTlv(UCHAR *Buffer, USHORT *Used, USHORT Tag, const VOID *Value, USHORT Length) {
    if (*Used > 1024 || Length > 1024u - *Used || 1024u - *Used - Length < 4) return FALSE;
    CenPut16(Buffer + *Used, Tag); CenPut16(Buffer + *Used + 2, Length);
    RtlCopyMemory(Buffer + *Used + 4, Value, Length); *Used = (USHORT)(*Used + 4 + Length);
    return TRUE;
}
NTSTATUS WifiConnect(WIFI_DEVICE *W, const CEN_WIFI_CONNECT *R) {
    UCHAR payload[1024] = {0}, rsn[20] = {1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
    UCHAR ssid[35], key[66], timeouts[20], mld[12], zero = 0, pmf;
    static const ULONG durations[] = {260, 6000, 2000, 15000, 300};
    CEN_WIFI_BSS *bss = NULL;
    USHORT used = 130, slot; ULONG i; UINT64 deadline; NTSTATUS status;
    if (R->Version != CEN_WIFI_ABI || !R->SsidLength || R->SsidLength > 32 ||
        R->PassphraseLength < 8 || R->PassphraseLength > 63) return STATUS_INVALID_PARAMETER;
    if (!W->Ready || W->Connected || W->UsedSession) return STATUS_INVALID_DEVICE_STATE;
    for (i = 0; i < W->Scan.Count; ++i) {
        CEN_WIFI_BSS *b = &W->Scan.Entries[i];
        if (RtlCompareMemory(b->Bssid, R->Bssid, 6) == 6 && b->SsidLength == R->SsidLength &&
            RtlCompareMemory(b->Ssid, R->Ssid, R->SsidLength) == R->SsidLength) { bss = b; break; }
    }
    if (!bss || !bss->Wpa2Ccmp || bss->Band > 1) return STATUS_NOT_SUPPORTED;
    payload[0] = 1; RtlCopyMemory(payload + 1, R->Bssid, 6);
    payload[7] = bss->Channel; payload[8] = bss->Band;
    payload[0x47] = 4; CenPut16(payload + 0x48, 4); CenPut16(payload + 0x4a, 32);
    RtlCopyMemory(payload + 0x4c, R->Pmk, 32);
    for (i = 0; i < RTL_NUMBER_OF(durations); ++i) CenPut32(timeouts + i * 4, durations[i]);
    ssid[0] = 1; ssid[1] = 4; ssid[2] = R->SsidLength;
    RtlCopyMemory(ssid + 3, R->Ssid, R->SsidLength);
    CenPut16(rsn + 18, bss->RsnCapabilities); pmf = (UCHAR)!!(bss->RsnCapabilities & 0x80);
    CenPut16(key, R->PassphraseLength); RtlCopyMemory(key + 2, R->Passphrase, R->PassphraseLength);
    RtlFillMemory(mld, sizeof(mld), 0xff); mld[0] = 1; mld[1] = 0; mld[2] = 1; mld[11] = 3;
    if (!WifiTlv(payload, &used, 304, &zero, 1) ||
        !WifiTlv(payload, &used, 0xf913, timeouts, sizeof(timeouts)) ||
        !WifiTlv(payload, &used, 342, ssid, (USHORT)(3 + R->SsidLength)) ||
        !WifiTlv(payload, &used, 48, rsn, sizeof(rsn)) ||
        !WifiTlv(payload, &used, 313, key, (USHORT)(2 + R->PassphraseLength)) ||
        !WifiTlv(payload, &used, 316, &pmf, 1) || !WifiTlv(payload, &used, 376, mld, sizeof(mld))) {
        status = STATUS_BUFFER_OVERFLOW; goto out;
    }
    W->UsedSession = TRUE;
    W->ConnectDone = FALSE; W->DisconnectDone = FALSE; slot = W->CommandHead;
    status = WifiCommand(W, 131072, payload, used);
    deadline = CenNow() + 15000;
    while (NT_SUCCESS(status) && !W->ConnectDone && !W->DisconnectDone && CenNow() < deadline) {
        if (W->Stopping) { status = STATUS_CANCELLED; break; }
        status = WifiPoll(W); CenDelay(1);
    }
    if (NT_SUCCESS(status) && (!W->ConnectDone || W->ConnectStatus || W->DisconnectDone))
        status = W->ConnectDone ? STATUS_NETWORK_UNREACHABLE : CenFault(&W->Bus, STATUS_IO_TIMEOUT);
    /* No DMA buffer scrub on ambiguous completion; preserve ownership until
     * quiesce. Local and METHOD_BUFFERED copies are always scrubbed below. */
    if (!W->Bus.Faulted && CenIndex(&W->Bus, 1, 1) == W->CommandHead)
        RtlSecureZeroMemory(W->Bus.Window.Va + ControlBuffers[1] + slot * 2048, 2048);
    if (NT_SUCCESS(status) && !W->DataReady) status = STATUS_DEVICE_NOT_READY;
    if (NT_SUCCESS(status)) {
        status = WifiDataRing(W, TRUE, 25, 25, 0x540000, 128, 76, 18, 3);
        if (NT_SUCCESS(status)) W->NormalTxOpened = TRUE;
    }
    if (NT_SUCCESS(status)) WifiLink(W, TRUE);
out:
    RtlSecureZeroMemory(payload, sizeof(payload)); RtlSecureZeroMemory(key, sizeof(key));
    return status;
}
NTSTATUS WifiDisconnect(WIFI_DEVICE *W) {
    UCHAR payload[16] = {0};
    NTSTATUS status;
    WifiLink(W, FALSE); CenFifoClear(&W->Tx); CenFifoClear(&W->Rx);
    CenPut16(payload, 3); /* Deauthentication: station is leaving. */
    CenPut16(payload + 8, 328); CenPut16(payload + 10, 4);
    status = WifiCommand(W, 131073, payload, sizeof(payload));
    if (status == STATUS_DEVICE_PROTOCOL_ERROR && W->ReplyStatus == 326) status = STATUS_SUCCESS;
    /* TR25 lifecycle/reconnection is deliberately not guessed. A fresh
     * platform lease is required before another association in this version. */
    W->Ready = FALSE; return status;
}
