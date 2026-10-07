/* SPDX-License-Identifier: MIT
 * Native M5 queued I/O. The half-duplex StartIo/ISR/timer callbacks own the
 * interrupt lock. Timer/reset hold only StartIo lock and synchronize with ISR.
 * DPC takes that same lock only for queue state transitions;
 * request completion and read bounce copies happen outside it.
 * Keep default builds on the qualified polling backend until hardware gates.
 */
#define ASYNC_FREE 0u
#define ASYNC_STARTED 1u
#define ASYNC_DONE 2u
#define ASYNC_COPYING 3u
#define ASYNC_INTMS 0x0cu
#define ASYNC_INTMC 0x10u
#if NTASI_ANS_DEBUG_RECORD
__declspec(dllexport) volatile ULONGLONG AppleNvmeAsyncRecord[16] = {
    0x474244434e595341ULL /* "ASYNCDBG" */
};
#define ASYNC_RECORD(i,v) (AppleNvmeAsyncRecord[i]=(ULONGLONG)(v))
#define ASYNC_COUNT(i) (AppleNvmeAsyncRecord[i]++)
#else
#define ASYNC_RECORD(i,v) ((void)0)
#define ASYNC_COUNT(i) ((void)0)
#endif
static VOID AsyncDpc(PSTOR_DPC Dpc, PVOID Extension, PVOID Arg1, PVOID Arg2);
static VOID AsyncTimer(PVOID Extension);
static VOID AsyncBeginAbort(PAPPLE_NVME_ADAPTER a, UCHAR Status);
static VOID AsyncDrain(PAPPLE_NVME_ADAPTER a, BOOLEAN QueueRetry);
static BOOLEAN AsyncStartIo(PAPPLE_NVME_ADAPTER a, PSCSI_REQUEST_BLOCK Srb,
                            BOOLEAN FenceSubmission);
static VOID AsyncCompleteImmediate(PAPPLE_NVME_ADAPTER a, PSCSI_REQUEST_BLOCK Srb)
{
    if (a->AsyncFence == Srb) a->AsyncFence = NULL;
    CompleteRequest(a, Srb);
}

static ULONGLONG AsyncDeadline(PSCSI_REQUEST_BLOCK Srb)
{
    /* Begin quiescence before Storport's own timeout can revoke the SRB. */
    ULONG seconds = Srb->TimeOutValue ? Srb->TimeOutValue : 30u;
    ULONGLONG interval = seconds > 1 ?
        (ULONGLONG)(seconds - 1u) * 10000000u : 5000000u;
    return KeQueryInterruptTime() + interval;
}
static VOID AsyncArmTimer(PAPPLE_NVME_ADAPTER a)
{
    if (!a->AsyncTimerArmed && (a->AsyncCount || a->AsyncFence || a->AsyncReset)) {
        a->AsyncTimerArmed = TRUE;
        StorPortNotification(RequestTimerCall, a, AsyncTimer, 10000u);
    }
}
static VOID AsyncQueueDpc(PAPPLE_NVME_ADAPTER a)
{
    (VOID)StorPortIssueDpc(a, &a->AsyncDpc, NULL, NULL);
}
static BOOLEAN AsyncAllocate(PAPPLE_NVME_ADAPTER a)
{
    ULONGLONG dma = 0;
    SIZE_T stride = APPLE_NVME_PRP_LIST_PAGES * NTASI_ANS_PRP_PAGE_SIZE;
    PUCHAR pages = PoolAllocate(a, APPLE_NVME_ASYNC_TAGS * stride,
                               NTASI_ANS_PRP_PAGE_SIZE, &dma);
    if (!pages) return FALSE;
    for (ULONG tag = 0; tag < APPLE_NVME_ASYNC_TAGS; tag++) {
        for (ULONG j = 0; j < APPLE_NVME_PRP_LIST_PAGES; j++) {
            SIZE_T offset = tag * stride + j * NTASI_ANS_PRP_PAGE_SIZE;
            a->AsyncRequest[tag].Prp[j].entries = (uint64_t *)(pages + offset);
            a->AsyncRequest[tag].Prp[j].dma_address = dma + offset;
        }
    }
    for (ULONG j = 0; j < APPLE_NVME_ASYNC_BOUNCES; j++) {
        a->AsyncBounce[j].Cpu = PoolAllocate(a, APPLE_NVME_MAX_TRANSFER,
                                            NTASI_ANS_DATA_ALIGN,
                                            &a->AsyncBounce[j].Dma);
        if (!a->AsyncBounce[j].Cpu) return FALSE;
    }
    return TRUE;
}
static VOID AsyncEnable(PAPPLE_NVME_ADAPTER a)
{
    StorPortInitializeDpc(a, &a->AsyncDpc, AsyncDpc);
    a->AsyncEnabled = TRUE;
    NvmeWrite32(a, ASYNC_INTMC, 1u); /* NVMe vector0, like Linux's INTMC enable. */
    ASYNC_RECORD(1, 1);
}
static ULONG AsyncFreeTag(PAPPLE_NVME_ADAPTER a)
{
    for (ULONG tag = APPLE_NVME_ASYNC_FIRST_TAG; tag < APPLE_NVME_ASYNC_TAGS; tag++)
        if (a->AsyncRequest[tag].State == ASYNC_FREE) return tag;
    return APPLE_NVME_ASYNC_TAGS;
}
static VOID AsyncBeginAbort(PAPPLE_NVME_ADAPTER a, UCHAR Status)
{
    if (a->AsyncAborting) return;
    a->AsyncAborting = TRUE; a->AsyncAbortStatus = Status;
    a->Fatal = TRUE; a->HardwareReady = FALSE; a->Stopping = TRUE;
    a->AsyncIrqMasked = TRUE;
    NvmeWrite32(a, ASYNC_INTMS, 1u);
    NvmeWrite32(a, NTASI_ANS_REG_CC,
                NvmeRead32(a, NTASI_ANS_REG_CC) & ~NTASI_ANS_CC_EN);
    ASYNC_RECORD(9, Status);
    AsyncArmTimer(a);
}
static VOID AsyncSubmitFence(PAPPLE_NVME_ADAPTER a)
{
    struct ntasi_ans_sqe command;
    ULONG tag;
    if (!a->AsyncFence || a->AsyncCount || a->AsyncAborting) return;
    ULONGLONG lba; ULONG blocks; BOOLEAN write, fua;
    if (a->AsyncFence->Function == SRB_FUNCTION_EXECUTE_SCSI &&
        ParseReadWrite(a->AsyncFence->Cdb, &lba, &blocks, &write, &fua)) {
        (VOID)AsyncStartIo(a, a->AsyncFence, TRUE);
        return;
    }
    tag = AsyncFreeTag(a);
    if (tag == APPLE_NVME_ASYNC_TAGS) return;
    struct apple_nvme_async_request *r = &a->AsyncRequest[tag];
    r->Srb = a->AsyncFence; r->Deadline = a->AsyncFenceDeadline;
    r->Bounce = -1; r->Bytes = 0; r->Write = FALSE; r->State = ASYNC_STARTED;
    a->AsyncCount++;
    ntasi_ans_cmd_flush(&command, a->BlockDevice.media.nsid);
    if (ntasi_ans_controller_submit(&a->Controller, &a->Controller.io,
            &command, NTASI_ANS_DMA_FROM_DEVICE, (uint8_t)tag) != 0)
        AsyncBeginAbort(a, SRB_STATUS_ERROR);
    ASYNC_COUNT(8);
    AsyncArmTimer(a);
}
static VOID AsyncDrain(PAPPLE_NVME_ADAPTER a, BOOLEAN QueueRetry)
{
    struct ntasi_ans_controller *c = &a->Controller;
    struct ntasi_ans_cqe completion;
    uint32_t tcb;
    BOOLEAN progress = FALSE, busy = FALSE;
    if (a->AsyncAborting) return;
    for (ULONG n = 0; n < APPLE_NVME_ASYNC_TAGS; n++) {
        int status = ntasi_ans_controller_peek_completion(c, &c->io, &completion);
        if (!status) break;
        ULONG tag = completion.tag;
        if (status < 0 || tag < APPLE_NVME_ASYNC_FIRST_TAG ||
            tag >= APPLE_NVME_ASYNC_TAGS ||
            a->AsyncRequest[tag].State != ASYNC_STARTED) {
            ASYNC_RECORD(10, tag); AsyncBeginAbort(a, SRB_STATUS_ERROR); break;
        }
        status = ntasi_ans_controller_consume_completion(c, &c->io,
                                                        &completion, &tcb, false);
        if (status == 2) { ASYNC_COUNT(6); busy = TRUE; break; }
        if (status < 0) { AsyncBeginAbort(a, SRB_STATUS_ERROR); break; }
        if (!status) break;
        struct apple_nvme_async_request *r = &a->AsyncRequest[tag];
        r->Status = (!tcb && !ntasi_ans_cqe_code(completion.status)) ?
                    SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
        r->State = ASYNC_DONE;
        ASYNC_COUNT(3); progress = TRUE;
    }
    if (progress) {
        ntasi_ans_controller_ack_completion(c, &c->io);
        AsyncQueueDpc(a);
    }
    if (busy) {
        /* Do not spin or EOI an asserted level repeatedly. First retry from
         * DPC; if still busy, the existing timeout timer retains the CID. */
        a->AsyncIrqMasked = TRUE;
        NvmeWrite32(a, ASYNC_INTMS, 1u);
        if (QueueRetry) AsyncQueueDpc(a);
        AsyncArmTimer(a);
    } else if (a->AsyncIrqMasked && !a->AsyncAborting) {
        a->AsyncIrqMasked = FALSE; NvmeWrite32(a, ASYNC_INTMC, 1u);
    }
    ASYNC_COUNT(5);
}
static BOOLEAN AsyncStartIo(PAPPLE_NVME_ADAPTER a, PSCSI_REQUEST_BLOCK Srb,
                            BOOLEAN FenceSubmission)
{
    ULONGLONG lba = 0;
    ULONG blocks = 0, bytes = 0, tag;
    BOOLEAN write = FALSE, fua = FALSE, flush;
    struct ntasi_ans_prp_mapping mapping;
    struct ntasi_ans_sqe command;
    PSTOR_SCATTER_GATHER_LIST sg;
    int status = NTASI_ANS_PRP_ERR_LAYOUT;
    if (Srb->Function == SRB_FUNCTION_RESET_DEVICE ||
        Srb->Function == SRB_FUNCTION_RESET_LOGICAL_UNIT) {
        if (a->AsyncReset) goto Busy;
        a->AsyncReset = Srb;
        /* No success until the native restart protocol exists. Keep this SRB
         * owned until the old controller and all prior DMA/SRBs are retired. */
        AsyncBeginAbort(a, SRB_STATUS_BUS_RESET);
        return TRUE;
    }
    flush = Srb->Function == SRB_FUNCTION_FLUSH || Srb->Function == SRB_FUNCTION_SHUTDOWN ||
        (Srb->Function == SRB_FUNCTION_EXECUTE_SCSI &&
         (Srb->Cdb[0] == SCSIOP_SYNCHRONIZE_CACHE ||
          Srb->Cdb[0] == SCSIOP_SYNCHRONIZE_CACHE16));
    if (!flush && (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI ||
        !ParseReadWrite(Srb->Cdb, &lba, &blocks, &write, &fua))) return FALSE;
    if (write && a->ScsiPolicy.read_only) {
        SetSense(Srb, APPLE_NVME_SENSE_DATA_PROTECT, APPLE_NVME_ASC_WRITE_PROTECTED);
        AsyncCompleteImmediate(a, Srb); return TRUE;
    }
    if (flush && a->ScsiPolicy.read_only) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS; Srb->DataTransferLength = 0;
        AsyncCompleteImmediate(a, Srb); return TRUE;
    }
    if (a->AsyncFence && !FenceSubmission) goto Busy;
    if (flush) {
        a->AsyncFence = Srb; a->AsyncFenceDeadline = AsyncDeadline(Srb);
        AsyncSubmitFence(a); AsyncArmTimer(a); return TRUE;
    }
    if (blocks == 0 && Srb->DataTransferLength == 0) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS; AsyncCompleteImmediate(a, Srb); return TRUE;
    }
    if (!blocks || blocks > APPLE_NVME_MAX_TRANSFER / a->BlockDevice.media.block_size ||
        (bytes = blocks * a->BlockDevice.media.block_size) != Srb->DataTransferLength ||
        !Srb->DataBuffer) {
        SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ASC_INVALID_FIELD);
        AsyncCompleteImmediate(a, Srb); return TRUE;
    }
    if (lba >= a->BlockDevice.media.block_count ||
        blocks > a->BlockDevice.media.block_count - lba) {
        SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ASC_LBA_OUT_OF_RANGE);
        AsyncCompleteImmediate(a, Srb); return TRUE;
    }
    if (!FenceSubmission && (Srb->SrbFlags & SRB_FLAGS_QUEUE_ACTION_ENABLE) &&
        Srb->QueueAction == SRB_ORDERED_QUEUE_TAG_REQUEST) {
        a->AsyncFence = Srb; a->AsyncFenceDeadline = AsyncDeadline(Srb);
        if (a->AsyncCount) { AsyncArmTimer(a); return TRUE; }
    }
    tag = AsyncFreeTag(a);
    if (tag == APPLE_NVME_ASYNC_TAGS) goto Busy;
    struct apple_nvme_async_request *r = &a->AsyncRequest[tag];
    r->Bounce = -1;
    sg = StorPortGetScatterGatherList(a, Srb);
    if (sg && sg->NumberOfElements && sg->NumberOfElements <= APPLE_NVME_MAX_BREAKS) {
        for (ULONG j = 0; j < sg->NumberOfElements; j++) {
            a->DmaSegments[j].address = sg->List[j].PhysicalAddress.QuadPart;
            a->DmaSegments[j].length = sg->List[j].Length;
        }
        if (!M5ResolveSegments(a, sg->NumberOfElements)) {
            SetSense(Srb, SCSI_SENSE_HARDWARE_ERROR, 0x44);
            AsyncCompleteImmediate(a, Srb); return TRUE;
        }
        status = ntasi_ans_prp_build(a->DmaSegments, sg->NumberOfElements, bytes,
                                     r->Prp, APPLE_NVME_PRP_LIST_PAGES, &mapping);
    }
    if (status != NTASI_ANS_PRP_OK) {
        for (ULONG j = 0; j < APPLE_NVME_ASYNC_BOUNCES; j++) {
            if (!a->AsyncBounce[j].Used) { r->Bounce = (LONG)j; break; }
        }
        if (r->Bounce < 0) goto Busy;
        struct apple_nvme_async_bounce *b = &a->AsyncBounce[r->Bounce];
        struct ntasi_ans_dma_segment segment = {b->Dma, bytes};
        if (ntasi_ans_prp_build(&segment, 1, bytes, r->Prp,
                                APPLE_NVME_PRP_LIST_PAGES, &mapping)) {
            SetSense(Srb, SCSI_SENSE_HARDWARE_ERROR, 0x44);
            AsyncCompleteImmediate(a, Srb); return TRUE;
        }
        b->Used = TRUE;
        if (write) RtlCopyMemory(b->Cpu, Srb->DataBuffer, bytes);
        ASYNC_COUNT(7);
    }
    r->Srb = Srb; r->Bytes = bytes; r->Write = write;
    r->Deadline = a->AsyncFence == Srb ? a->AsyncFenceDeadline : AsyncDeadline(Srb);
    r->State = ASYNC_STARTED;
    a->AsyncCount++; ASYNC_COUNT(2);
#if NTASI_ANS_DEBUG_RECORD
    if (a->AsyncCount > AppleNvmeAsyncRecord[4]) ASYNC_RECORD(4, a->AsyncCount);
#endif
    ntasi_ans_cmd_rw(&command, write ? NTASI_ANS_CMD_WRITE : NTASI_ANS_CMD_READ,
        a->BlockDevice.media.nsid, lba, (blocks - 1u) | (fua ? NVME_CDW12_FUA : 0u),
        mapping.prp1, mapping.prp2);
    if (ntasi_ans_controller_submit(&a->Controller, &a->Controller.io, &command,
            write ? NTASI_ANS_DMA_TO_DEVICE : NTASI_ANS_DMA_FROM_DEVICE,
            (uint8_t)tag)) AsyncBeginAbort(a, SRB_STATUS_ERROR);
    AsyncArmTimer(a); return TRUE;
Busy:
    Srb->SrbStatus = SRB_STATUS_BUSY;
    AsyncCompleteImmediate(a, Srb); return TRUE;
}
struct async_detach {
    ULONG Tag;
    struct apple_nvme_async_request Request;
};
static BOOLEAN AsyncDetach(PVOID Extension, PVOID Opaque)
{
    PAPPLE_NVME_ADAPTER a = Extension;
    struct async_detach *d = Opaque;
    if (a->AsyncIrqMasked && !a->AsyncAborting) AsyncDrain(a, FALSE);
    for (ULONG tag = APPLE_NVME_ASYNC_FIRST_TAG; tag < APPLE_NVME_ASYNC_TAGS; tag++) {
        if (a->AsyncRequest[tag].State != ASYNC_DONE) continue;
        d->Tag = tag; d->Request = a->AsyncRequest[tag];
        a->AsyncRequest[tag].State = ASYNC_COPYING;
        return TRUE;
    }
    d->Tag = APPLE_NVME_ASYNC_TAGS;
    if (a->AsyncReset && !a->AsyncResetCopying && !a->AsyncCount && !a->AsyncFence &&
        !a->Controller.enabled) {
        RtlZeroMemory(&d->Request, sizeof(d->Request));
        d->Request.Srb = a->AsyncReset;
        d->Request.Bounce = -1;
        d->Request.Status = SRB_STATUS_ERROR;
        a->AsyncResetCopying = TRUE;
        return TRUE;
    }
    return FALSE;
}
static BOOLEAN AsyncRetire(PVOID Extension, PVOID Opaque)
{
    PAPPLE_NVME_ADAPTER a = Extension;
    struct async_detach *d = Opaque;
    if (d->Tag == APPLE_NVME_ASYNC_TAGS) {
        if (!a->AsyncResetCopying || a->AsyncReset != d->Request.Srb) return FALSE;
        a->AsyncReset = NULL;
        a->AsyncResetCopying = FALSE;
        return TRUE;
    }
    struct apple_nvme_async_request *r = &a->AsyncRequest[d->Tag];
    if (r->State != ASYNC_COPYING || r->Srb != d->Request.Srb) return FALSE;
    if (r->Bounce >= 0) a->AsyncBounce[r->Bounce].Used = FALSE;
    if (r->Srb == a->AsyncFence) a->AsyncFence = NULL;
    r->Srb = NULL; r->State = ASYNC_FREE; a->AsyncCount--;
    AsyncSubmitFence(a);
    return TRUE;
}
static VOID AsyncDpc(PSTOR_DPC Dpc, PVOID Extension, PVOID Arg1, PVOID Arg2)
{
    PAPPLE_NVME_ADAPTER a = Extension;
    UNREFERENCED_PARAMETER(Dpc); UNREFERENCED_PARAMETER(Arg1); UNREFERENCED_PARAMETER(Arg2);
    for (ULONG n = 0; n < APPLE_NVME_ASYNC_TAGS; n++) {
        struct async_detach d;
        if (!StorPortSynchronizeAccess(a, AsyncDetach, &d)) break;
        PSCSI_REQUEST_BLOCK Srb = d.Request.Srb;
        if (d.Request.Status == SRB_STATUS_SUCCESS && d.Request.Bounce >= 0 && !d.Request.Write)
            RtlCopyMemory(Srb->DataBuffer, a->AsyncBounce[d.Request.Bounce].Cpu, d.Request.Bytes);
        Srb->SrbStatus = d.Request.Status;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        if (d.Request.Status == SRB_STATUS_ERROR &&
            Srb->Function == SRB_FUNCTION_EXECUTE_SCSI)
            SetSense(Srb, SCSI_SENSE_HARDWARE_ERROR, 0x44);
        if (d.Request.Status != SRB_STATUS_SUCCESS || !d.Request.Bytes)
            Srb->DataTransferLength = 0;
        if (!StorPortSynchronizeAccess(a, AsyncRetire, &d)) {
            /* Do not double-complete if an ownership invariant was violated. */
            ASYNC_RECORD(11, d.Tag); continue;
        }
        CompleteRequest(a, Srb); /* No accesses to Srb after this point. */
    }
}
static BOOLEAN AsyncTimerLocked(PVOID Extension, PVOID Opaque)
{
    PAPPLE_NVME_ADAPTER a = Extension;
    UNREFERENCED_PARAMETER(Opaque);
    a->AsyncTimerArmed = FALSE;
    if (!a->AsyncCount && !a->AsyncFence && !a->AsyncReset) return TRUE;
    if (a->AsyncAborting) {
        if (!(NvmeRead32(a, NTASI_ANS_REG_CSTS) & NTASI_ANS_CSTS_RDY)) {
            a->Controller.enabled = false;
            for (ULONG tag = APPLE_NVME_ASYNC_FIRST_TAG; tag < APPLE_NVME_ASYNC_TAGS; tag++) {
                struct apple_nvme_async_request *r = &a->AsyncRequest[tag];
                if (r->State != ASYNC_STARTED) continue;
                if (M5UnmapCommand(a, false, (uint16_t)tag)) continue;
                r->Status = a->AsyncAbortStatus; r->State = ASYNC_DONE;
            }
            if (a->AsyncFence && !a->AsyncCount) {
                ULONG tag = AsyncFreeTag(a);
                if (tag >= APPLE_NVME_ASYNC_TAGS) { AsyncArmTimer(a); return TRUE; }
                struct apple_nvme_async_request *r = &a->AsyncRequest[tag];
                r->Srb = a->AsyncFence; r->Bounce = -1;
                r->Bytes = 0; r->Status = a->AsyncAbortStatus; r->State = ASYNC_DONE;
                a->AsyncCount++;
            }
            AsyncQueueDpc(a);
        }
    } else {
        ULONGLONG now = KeQueryInterruptTime();
        if (NvmeRead32(a, NTASI_ANS_REG_CSTS) & NTASI_ANS_CSTS_CFS)
            AsyncBeginAbort(a, SRB_STATUS_ERROR);
        for (ULONG tag = APPLE_NVME_ASYNC_FIRST_TAG; tag < APPLE_NVME_ASYNC_TAGS; tag++)
            if (a->AsyncRequest[tag].State == ASYNC_STARTED &&
                now >= a->AsyncRequest[tag].Deadline) AsyncBeginAbort(a, SRB_STATUS_TIMEOUT);
        if (a->AsyncFence && now >= a->AsyncFenceDeadline)
            AsyncBeginAbort(a, SRB_STATUS_TIMEOUT);
        if (a->AsyncIrqMasked && !a->AsyncAborting) AsyncDrain(a, FALSE);
    }
    AsyncArmTimer(a);
    return TRUE;
}
static VOID AsyncTimer(PVOID Extension)
{
    /* HW_TIMER executes at DISPATCH_LEVEL with StartIo lock, so ISR can still
     * preempt it. The control batch and CQ state require interrupt lock. */
    (VOID)StorPortSynchronizeAccess(Extension, AsyncTimerLocked, NULL);
}
static BOOLEAN AsyncResetBusLocked(PVOID Extension, PVOID Opaque)
{
    PAPPLE_NVME_ADAPTER a = Extension;
    UNREFERENCED_PARAMETER(Opaque);
    AsyncBeginAbort(a, SRB_STATUS_BUS_RESET);
    return FALSE; /* Boot-pinned restart is still unsupported. */
}
static BOOLEAN AsyncStopGate(PVOID Extension, PVOID Opaque)
{
    PAPPLE_NVME_ADAPTER a = Extension;
    UNREFERENCED_PARAMETER(Opaque);
    a->Stopping = TRUE;
    if (a->AsyncCount || a->AsyncFence) {
        AsyncBeginAbort(a, SRB_STATUS_BUS_RESET); return FALSE;
    }
    a->AsyncEnabled = FALSE;
    return TRUE;
}
