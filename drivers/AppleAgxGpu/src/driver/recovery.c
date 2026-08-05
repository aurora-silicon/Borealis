/* SPDX-License-Identifier: MIT */
/*
 * Windows adapter for the AGX firmware halt/resume recovery handshake.
 *
 * Before this file, a Fault or Timeout Event message was terminal: the ISR
 * poisoned the completion path, cleared FirmwareBooted, and the adapter stayed
 * dead until the machine was rebooted. During bring-up faults are the expected
 * outcome of nearly every early submission, so that policy costs one reboot per
 * experiment. Asahi instead resumes the firmware in place, which is what this
 * adapter does.
 *
 * The protocol itself lives in cores/agx-recovery-core, which is pure and
 * host-tested, and is cited line-by-line to linux-asahi's
 * `GpuManager::recover()` (gpu.rs:1058-1091). This file only supplies the
 * platform half:
 *
 *   - locating fw_status in the published initdata graph,
 *   - cache maintenance so each observation is a real firmware value rather
 *     than a stale line, and each store is visible to firmware,
 *   - the 1-us stall that turns the core's poll budget into Asahi's 100 ms,
 *   - honest reporting of what happened.
 *
 * ChannelError recovery is also wired here.  Its platform half is deliberately
 * small: the event path resolves the exact QueueInfo DVA, this file appends the
 * source-pinned RecoverChannel message to the private DeviceControl ring, rings
 * the DevCtrl doorbell, and waits for firmware to consume that one command.
 * That is the same transaction Asahi performs in gpu.rs:1507-1537; a malformed
 * ring, missing AP power, failed doorbell, or timeout remains fail-closed.
 */

#include "agxkmd.h"

/* Asahi's HALT_ENTER_TIMEOUT is 100 ms (gpu.rs:139); a 1-us stall per
 * observation reproduces it exactly. */
#define AGXKMD_RECOVERY_STALL_USEC 1u
#define AGXKMD_RECOVERY_CHANNEL_POLL_LIMIT 1000000u

static volatile struct ntasi_agx_initdata_fw_status *
AgxkmdRecoveryFwStatus(PAGXKMD_DEVICE_CONTEXT Dev,
                       PAGXKMD_INITDATA_ALLOCATION *OutRecord)
{
    PAGXKMD_INITDATA_ALLOCATION record;

    if (Dev == NULL || !Dev->InitdataGraphReady ||
        !Dev->InitdataPublishedToFirmware ||
        Dev->InitdataAllocationCount <= NTASI_AGX_INITDATA_ALLOC_FW_STATUS)
        return NULL;
    record = &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS];
    if (!record->PrimaryMapped || record->Backing.CpuAddress == NULL ||
        record->Backing.Mdl == NULL ||
        record->Backing.Size < sizeof(struct ntasi_agx_initdata_fw_status))
        return NULL;
    if (OutRecord != NULL)
        *OutRecord = record;
    return (volatile struct ntasi_agx_initdata_fw_status *)
        record->Backing.CpuAddress;
}

/* Make the next read of the firmware-shared page observe firmware's value. */
static VOID
AgxkmdRecoveryInvalidate(PAGXKMD_INITDATA_ALLOCATION Record)
{
    if (Record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(Record->Backing.Mdl, TRUE, TRUE);
    KeMemoryBarrier();
}

/* Make a store to the firmware-shared page visible to firmware. */
static VOID
AgxkmdRecoveryFlush(PAGXKMD_INITDATA_ALLOCATION Record)
{
    KeMemoryBarrier();
    if (Record->Backing.CacheType == MmCached)
        KeFlushIoBuffers(Record->Backing.Mdl, FALSE, TRUE);
}

/*
 * Run the halt/resume handshake to completion.
 *
 * Returns STATUS_SUCCESS only when firmware was observed halted and both
 * ordered stores were published. That means "resume was requested", not "the
 * GPU is proven healthy" -- only subsequent firmware traffic shows that, so the
 * caller must not treat success as a guarantee.
 *
 * Any other outcome leaves firmware in whatever state it was already in and
 * returns a failure the caller converts into the existing fail-closed poison
 * path. Callers must be at PASSIVE_LEVEL (the ISR is a passive ISR).
 */
NTSTATUS
AgxkmdRecoveryHaltResume(PAGXKMD_DEVICE_CONTEXT Dev,
                          PAGXKMD_RECOVERY_REPORT Report)
{
    struct ntasi_agx_recovery recovery;
    PAGXKMD_INITDATA_ALLOCATION record = NULL;
    volatile struct ntasi_agx_initdata_fw_status *fwStatus;
    uint32_t guard;

    if (Report != NULL)
        RtlZeroMemory(Report, sizeof(*Report));
    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    fwStatus = AgxkmdRecoveryFwStatus(Dev, &record);
    if (fwStatus == NULL) {
        /* No published fw_status means there is nothing to hand a resume to.
         * This is not a protocol violation, just an unrecoverable adapter. */
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: recovery unavailable, fw_status is not "
                   "published\n");
        return STATUS_DEVICE_NOT_READY;
    }

    if (ntasi_agx_recovery_begin_halt_resume(
            &recovery, NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US) !=
        NTASI_AGX_RECOVERY_OK)
        return STATUS_INTERNAL_ERROR;

    /*
     * The core is a strict state machine: every iteration is one fresh
     * observation followed by at most one authorized action. The guard bound is
     * belt-and-braces only -- the budget already terminates the walk.
     */
    for (guard = 0; guard <= NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US + 8u;
         guard++) {
        enum ntasi_agx_recovery_action action;
        uint64_t haltCount;
        uint32_t halted;
        BOOLEAN performed = TRUE;

        AgxkmdRecoveryInvalidate(record);
        haltCount = fwStatus->halt_count;
        halted = fwStatus->halted;

        if (ntasi_agx_recovery_step(&recovery, haltCount, halted, &action) !=
            NTASI_AGX_RECOVERY_OK) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: recovery state machine rejected a step\n");
            return STATUS_INTERNAL_ERROR;
        }
        if (action == NTASI_AGX_RECOVERY_ACTION_NONE)
            break;

        switch (action) {
        case NTASI_AGX_RECOVERY_ACTION_POLL_HALTED:
            KeStallExecutionProcessor(AGXKMD_RECOVERY_STALL_USEC);
            break;
        case NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED:
            /* gpu.rs:1085 -- strictly before the resume store. */
            fwStatus->halted = 0;
            AgxkmdRecoveryFlush(record);
            break;
        case NTASI_AGX_RECOVERY_ACTION_SET_RESUME:
            /* gpu.rs:1086. */
            fwStatus->resume = 1;
            AgxkmdRecoveryFlush(record);
            break;
        default:
            /* SEND_RECOVER_CHANNEL cannot arise from a halt/resume begin. */
            performed = FALSE;
            break;
        }
        if (ntasi_agx_recovery_ack(&recovery, action, performed) !=
            NTASI_AGX_RECOVERY_OK)
            return STATUS_INTERNAL_ERROR;
        if (!performed)
            break;
    }

    if (Report != NULL) {
        Report->HaltCountAtEntry = recovery.halt_count_at_entry;
        Report->HaltCountAtExit = recovery.halt_count_at_exit;
        Report->HaltedAtEntry = recovery.halted_at_entry;
        Report->PollCount = recovery.poll_count;
        Report->Succeeded = ntasi_agx_recovery_succeeded(&recovery) ?
            TRUE : FALSE;
    }

    if (!ntasi_agx_recovery_complete(&recovery)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: recovery walk did not terminate\n");
        return STATUS_INTERNAL_ERROR;
    }
    if (!ntasi_agx_recovery_succeeded(&recovery)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware did not halt within 100 ms "
                   "(halted=%lu at entry, %lu polls, halt_count %llu); no "
                   "resume was written\n",
                   (ULONG)recovery.halted_at_entry,
                   (ULONG)recovery.poll_count,
                   (unsigned long long)recovery.halt_count_at_exit);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
               "AppleAgxGpu: firmware resume published (halt_count %llu -> "
               "%llu, %lu polls); all previously in-flight work has been "
               "failed\n",
               (unsigned long long)recovery.halt_count_at_entry,
               (unsigned long long)recovery.halt_count_at_exit,
               (ULONG)recovery.poll_count);
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdRecoveryRtkitStatus(int Status)
{
    switch (Status) {
    case NTASI_AGX_RTKIT_TRANSPORT_OK:
        return STATUS_SUCCESS;
    case NTASI_RTKIT_RUNTIME_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case NTASI_RTKIT_RUNTIME_ERR_STATE:
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE:
        return STATUS_DEVICE_NOT_READY;
    case NTASI_RTKIT_RUNTIME_ERR_CRASHED:
    case NTASI_RTKIT_RUNTIME_ERR_PROTOCOL:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    default:
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

/*
 * Queue one DeviceControlMsg::RecoverChannel and wait until the firmware
 * advances the channel read pointer to the new write position.  The caller
 * owns the passive-level submission boundary, so no second producer can
 * change this private ring while the transaction is in flight.
 */
NTSTATUS
AgxkmdRecoveryRecoverChannel(PAGXKMD_DEVICE_CONTEXT Dev,
                             uint32_t PipeType,
                             uint64_t WorkQueueDva,
                             uint32_t EventValue)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXKMD_INITDATA_ALLOCATION privateRecord;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    struct ntasi_agx_ring ring;
    volatile LONG *readPointer;
    volatile LONG *writePointer;
    uint8_t *message;
    size_t messageOffset;
    size_t messageLength;
    uint32_t readIndex;
    uint32_t writeIndex;
    uint32_t nextWrite;
    int rc;

    if (Dev == NULL || PipeType > NTASI_AGX_PIPE_COMPUTE ||
        WorkQueueDva == 0)
        return STATUS_INVALID_PARAMETER;
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (!Dev->FirmwareBooted || !Dev->InitdataGraphReady ||
        !Dev->InitdataPublishedToFirmware || !Dev->RtkitInitialized ||
        !Dev->AscCpuStarted || !Dev->GpuPower.active)
        return STATUS_DEVICE_NOT_READY;
    {
        NTSTATUS initStatus =
            AgxkmdFirmwareObserveDeviceControlInitialize(Dev);

        if (initStatus == STATUS_PENDING)
            return STATUS_DEVICE_NOT_READY;
        if (!NT_SUCCESS(initStatus))
            return initStatus;
    }

    if (ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) !=
        NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    privateRecord = &Dev->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    sharedRecord = &Dev->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    if (!privateRecord->PrimaryMapped || privateRecord->Backing.CpuAddress == NULL ||
        privateRecord->Backing.Mdl == NULL || !sharedRecord->PrimaryMapped ||
        sharedRecord->Backing.CpuAddress == NULL || sharedRecord->Backing.Mdl == NULL ||
        privateRecord->Backing.CacheType != MmCached ||
        sharedRecord->Backing.CacheType != MmNonCached ||
        channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
        channel->message_size == 0 || channel->message_count < 2 ||
        channel->subchannels != 1 ||
        channel->message_count >
            channel->ring_size / (size_t)channel->message_size ||
        channel->ring_offset > privateRecord->Backing.Size ||
        channel->ring_size > privateRecord->Backing.Size - channel->ring_offset ||
        channel->state_offset > sharedRecord->Backing.Size ||
        channel->state_size < NTASI_AGX_CHANSTATE_WPTR + sizeof(*writePointer) ||
        channel->state_size > sharedRecord->Backing.Size - channel->state_offset ||
        NTASI_AGX_CHANSTATE_RPTR + sizeof(*readPointer) >
            sharedRecord->Backing.Size - channel->state_offset ||
        NTASI_AGX_CHANSTATE_WPTR + sizeof(*writePointer) >
            sharedRecord->Backing.Size - channel->state_offset)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    ring.count = channel->message_count;
    ring.msg_size = channel->message_size;
    readPointer = (volatile LONG *)((uint8_t *)sharedRecord->Backing.CpuAddress +
                                    channel->state_offset +
                                    NTASI_AGX_CHANSTATE_RPTR);
    writePointer = (volatile LONG *)((uint8_t *)sharedRecord->Backing.CpuAddress +
                                     channel->state_offset +
                                     NTASI_AGX_CHANSTATE_WPTR);
    KeMemoryBarrier();
    if (*readPointer < 0 || *writePointer < 0 ||
        (uint32_t)*readPointer >= ring.count ||
        (uint32_t)*writePointer >= ring.count)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    readIndex = (uint32_t)*readPointer;
    writeIndex = (uint32_t)*writePointer;
    nextWrite = ntasi_agx_ring_next(&ring, writeIndex);
    if (ntasi_agx_ring_full(&ring, writeIndex, readIndex))
        return STATUS_DEVICE_BUSY;
    messageOffset = channel->ring_offset +
                    (size_t)writeIndex * (size_t)channel->message_size;
    if (messageOffset < channel->ring_offset ||
        messageOffset > privateRecord->Backing.Size ||
        channel->message_size > privateRecord->Backing.Size - messageOffset)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    message = (uint8_t *)privateRecord->Backing.CpuAddress + messageOffset;
    messageLength = channel->message_size;
    rc = ntasi_agx_pack_device_control_recover_channel(
        &ntasi_agx_ver_g14x, PipeType, WorkQueueDva, EventValue,
        message, &messageLength);
    if (rc != NTASI_AGX_OK || messageLength != channel->message_size)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    if (privateRecord->Backing.CacheType == MmCached)
        KeFlushIoBuffers(privateRecord->Backing.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    *writePointer = (LONG)nextWrite;
    KeMemoryBarrier();

    rc = ntasi_agx_rtkit_transport_send(
        &Dev->RtkitTransport, NTASI_AGX_EP_DOORBELL,
        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
    if (rc != NTASI_AGX_RTKIT_TRANSPORT_OK) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: RecoverChannel DevCtrl doorbell failed (%d)\n",
                   rc);
        return AgxkmdRecoveryRtkitStatus(rc);
    }

    for (uint32_t attempt = 0;
         attempt < AGXKMD_RECOVERY_CHANNEL_POLL_LIMIT; attempt++) {
        LONG observed;

        /* The command-consumption acknowledgement lives in the shared
         * channel state, exactly like Asahi's TxChannel::wait_for(). Do not
         * service the ASC mailbox from this loop: the ISR/work-item pair owns
         * that FIFO, and consuming an unrelated RX doorbell here would lose
         * the Event notification that the outer completion loop must drain. */
        KeMemoryBarrier();
        observed = *readPointer;
        if (observed == (LONG)nextWrite)
            return STATUS_SUCCESS;
        if (observed < 0 || (uint32_t)observed >= ring.count)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        KeStallExecutionProcessor(AGXKMD_RECOVERY_STALL_USEC);
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: RecoverChannel command was not consumed\n");
    return STATUS_IO_TIMEOUT;
}
