/* Copyright (c) 2026 Aurora Silicon */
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
/* Queue close is retried by the deferred file-cleanup worker. Keep one
 * attempt bounded to 100 ms while retaining the exact SENT transaction. */
#define AGXKMD_CONTEXT_DESTROY_POLL_LIMIT 100000u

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

static NTSTATUS
AgxkmdRecoveryDeviceControlLive(
    PAGXKMD_DEVICE_CONTEXT Dev,
    struct ntasi_agx_devctrl_live *Live,
    PAGXKMD_INITDATA_ALLOCATION *OutPrivateRecord)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXKMD_INITDATA_ALLOCATION privateRecord;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    int rc;

    if (Dev == NULL || Live == NULL || OutPrivateRecord == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Live, sizeof(*Live));
    *OutPrivateRecord = NULL;
    rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    privateRecord = &Dev->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    sharedRecord = &Dev->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    if (!privateRecord->PrimaryMapped ||
        privateRecord->Backing.CpuAddress == NULL ||
        privateRecord->Backing.Mdl == NULL ||
        !sharedRecord->PrimaryMapped ||
        sharedRecord->Backing.CpuAddress == NULL ||
        sharedRecord->Backing.Mdl == NULL ||
        privateRecord->Backing.CacheType != MmCached ||
        sharedRecord->Backing.CacheType != MmNonCached ||
        channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
        channel->message_size == 0 || channel->message_count < 2u ||
        channel->subchannels != 1u ||
        channel->message_count >
            channel->ring_size / (size_t)channel->message_size ||
        channel->ring_offset > privateRecord->Backing.Size ||
        channel->ring_size >
            privateRecord->Backing.Size - channel->ring_offset ||
        channel->state_offset > sharedRecord->Backing.Size ||
        channel->state_size >
            sharedRecord->Backing.Size - channel->state_offset ||
        channel->state_size <
            NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Live->ring = (uint8_t *)privateRecord->Backing.CpuAddress +
                 channel->ring_offset;
    Live->ring_size = channel->ring_size;
    Live->state = (uint8_t *)sharedRecord->Backing.CpuAddress +
                  channel->state_offset;
    Live->state_size = channel->state_size;
    Live->message_count = channel->message_count;
    Live->message_size = channel->message_size;
    *OutPrivateRecord = privateRecord;
    return STATUS_SUCCESS;
}

/*
 * Linux Asahi flush_fw_cache() (gpu.rs:1375-1405) uses DestroyContext with
 * ctx_0=ctx_1=0xff and no context pointer. Firmware performs a full cache
 * flush without invalidating any live context. Keep the command and the
 * pre-command garbage snapshot retained together so a timeout retry cannot
 * enqueue a duplicate or collect memory the firmware has not licensed.
 */
NTSTATUS
AgxkmdRecoveryFlushFirmwareCache(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_agx_destroy_context context;
    struct ntasi_agx_devctrl_destroy_transaction *transaction;
    struct ntasi_agx_devctrl_live live;
    PAGXKMD_INITDATA_ALLOCATION privateRecord;
    NTSTATUS status;
    int rc;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (!Dev->FirmwareBooted || !Dev->InitdataGraphReady ||
        !Dev->InitdataPublishedToFirmware || !Dev->RtkitInitialized ||
        !Dev->AscCpuStarted || !Dev->GpuPower.active)
        return STATUS_DEVICE_NOT_READY;
    status = AgxkmdFirmwareObserveDeviceControlInitialize(Dev);
    if (status == STATUS_PENDING)
        return STATUS_DEVICE_NOT_READY;
    if (!NT_SUCCESS(status))
        return status;

    transaction = &Dev->HeapFlushTransaction;
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_IDLE &&
        !Dev->HeapFlushGarbageSnapshotted) {
        status = AgxkmdHeapGarbageSnapshot(Dev, &Dev->HeapFlushGarbage);
        if (!NT_SUCCESS(status))
            return status;
        Dev->HeapFlushGarbageSnapshotted = TRUE;
    }
    if (!Dev->HeapFlushGarbageSnapshotted)
        return STATUS_INVALID_DEVICE_STATE;

    status = AgxkmdRecoveryDeviceControlLive(
        Dev, &live, &privateRecord);
    if (!NT_SUCCESS(status))
        return status;
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_IDLE) {
        ntasi_agx_destroy_context_cache_flush_init(&context);
        rc = ntasi_agx_devctrl_destroy_prepare(
            &ntasi_agx_ver_g14x, &context, &live, transaction);
        if (rc != NTASI_AGX_OK)
            return rc == NTASI_AGX_ERR_RANGE ? STATUS_DEVICE_BUSY :
                                               STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_PREPARED) {
        rc = ntasi_agx_devctrl_destroy_write(&live, transaction);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_WRITTEN) {
        KeFlushIoBuffers(privateRecord->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        rc = ntasi_agx_devctrl_destroy_publish(&live, transaction);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        KeMemoryBarrier();
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED) {
        rc = ntasi_agx_rtkit_transport_send(
            &Dev->RtkitTransport, NTASI_AGX_EP_DOORBELL,
            ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
        if (rc != NTASI_AGX_RTKIT_TRANSPORT_OK)
            return AgxkmdRecoveryRtkitStatus(rc);
        rc = ntasi_agx_devctrl_destroy_mark_sent(transaction);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED)
        goto collect;
    if (transaction->state != NTASI_AGX_DEVCTRL_DESTROY_SENT)
        return STATUS_INVALID_DEVICE_STATE;

    for (uint32_t attempt = 0;
         attempt < AGXKMD_CONTEXT_DESTROY_POLL_LIMIT; attempt++) {
        bool acknowledged;

        KeMemoryBarrier();
        rc = ntasi_agx_devctrl_destroy_observe(
            &live, transaction, &acknowledged);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        if (acknowledged)
            goto collect;
        KeStallExecutionProcessor(AGXKMD_RECOVERY_STALL_USEC);
    }
    return STATUS_IO_TIMEOUT;

collect:
    status = AgxkmdHeapGarbageCollect(Dev, &Dev->HeapFlushGarbage);
    if (!NT_SUCCESS(status))
        return status;
    ntasi_agx_devctrl_destroy_transaction_init(transaction);
    RtlZeroMemory(&Dev->HeapFlushGarbage,
                  sizeof(Dev->HeapFlushGarbage));
    Dev->HeapFlushGarbageSnapshotted = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdRecoveryDrainFirmwareCacheFlush(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Dev->HeapFlushTransaction.state ==
            NTASI_AGX_DEVCTRL_DESTROY_IDLE &&
        !Dev->HeapFlushGarbageSnapshotted)
        return STATUS_SUCCESS;
    return AgxkmdRecoveryFlushFirmwareCache(Dev);
}

/*
 * Retire one firmware-observed queue context before any of its published
 * QueueMemory is unmapped or freed.
 *
 * The caller holds QueueLock, which makes the private DeviceControl ring
 * single-producer across the ring write, release-wptr publication, doorbell,
 * and bounded acknowledgement wait. The transaction itself lives inside
 * QueueMemory: after an accepted doorbell times out, the next deferred-close
 * attempt observes only that original rptr target and cannot enqueue a
 * duplicate DestroyContext.
 */
NTSTATUS
AgxkmdRecoveryDestroyContext(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    struct ntasi_agx_destroy_context context;
    struct ntasi_agx_devctrl_destroy_transaction *transaction;
    struct ntasi_agx_devctrl_live live;
    PAGXKMD_INITDATA_ALLOCATION privateRecord;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    BOOLEAN required;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Runtime == NULL)
        return STATUS_INVALID_PARAMETER;
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    status = AgxkmdRecoveryDrainFirmwareCacheFlush(Dev);
    if (!NT_SUCCESS(status))
        return status;

    status = AgxkmdQueueMemoryContextDestroySnapshot(
        Dev, Runtime, &context, &transaction, &required);
    if (!NT_SUCCESS(status) || !required)
        return status;
    if (!Dev->FirmwareBooted || !Dev->InitdataGraphReady ||
        !Dev->InitdataPublishedToFirmware || !Dev->RtkitInitialized ||
        !Dev->AscCpuStarted || !Dev->GpuPower.active)
        return STATUS_DEVICE_NOT_READY;
    status = AgxkmdFirmwareObserveDeviceControlInitialize(Dev);
    if (status == STATUS_PENDING)
        return STATUS_DEVICE_NOT_READY;
    if (!NT_SUCCESS(status))
        return status;

    rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    privateRecord = &Dev->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    sharedRecord = &Dev->InitdataAllocations[
        NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    if (!privateRecord->PrimaryMapped ||
        privateRecord->Backing.CpuAddress == NULL ||
        privateRecord->Backing.Mdl == NULL ||
        !sharedRecord->PrimaryMapped ||
        sharedRecord->Backing.CpuAddress == NULL ||
        sharedRecord->Backing.Mdl == NULL ||
        privateRecord->Backing.CacheType != MmCached ||
        sharedRecord->Backing.CacheType != MmNonCached ||
        channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
        channel->message_size == 0 || channel->message_count < 2u ||
        channel->subchannels != 1u ||
        channel->message_count >
            channel->ring_size / (size_t)channel->message_size ||
        channel->ring_offset > privateRecord->Backing.Size ||
        channel->ring_size >
            privateRecord->Backing.Size - channel->ring_offset ||
        channel->state_offset > sharedRecord->Backing.Size ||
        channel->state_size >
            sharedRecord->Backing.Size - channel->state_offset ||
        channel->state_size <
            NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(&live, sizeof(live));
    live.ring = (uint8_t *)privateRecord->Backing.CpuAddress +
                channel->ring_offset;
    live.ring_size = channel->ring_size;
    live.state = (uint8_t *)sharedRecord->Backing.CpuAddress +
                 channel->state_offset;
    live.state_size = channel->state_size;
    live.message_count = channel->message_count;
    live.message_size = channel->message_size;

    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_IDLE) {
        rc = ntasi_agx_devctrl_destroy_prepare(
            &ntasi_agx_ver_g14x, &context, &live, transaction);
        if (rc != NTASI_AGX_OK)
            return rc == NTASI_AGX_ERR_RANGE ? STATUS_DEVICE_BUSY :
                                               STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_PREPARED) {
        rc = ntasi_agx_devctrl_destroy_write(&live, transaction);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_WRITTEN) {
        /* The ring is cached/private. Flush the packed entry before the
         * portable transaction release-publishes the noncached shared wptr. */
        KeFlushIoBuffers(privateRecord->Backing.Mdl, FALSE, TRUE);
        KeMemoryBarrier();
        rc = ntasi_agx_devctrl_destroy_publish(&live, transaction);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        KeMemoryBarrier();
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED) {
        rc = ntasi_agx_rtkit_transport_send(
            &Dev->RtkitTransport, NTASI_AGX_EP_DOORBELL,
            ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
        if (rc != NTASI_AGX_RTKIT_TRANSPORT_OK)
            return AgxkmdRecoveryRtkitStatus(rc);
        /* Direct-send success is the irreversible boundary. This transition
         * cannot fail after the state check above; retain SENT on timeout so
         * a later close retry only observes the original after_wptr. */
        rc = ntasi_agx_devctrl_destroy_mark_sent(transaction);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (transaction->state == NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED) {
        status = AgxkmdQueueMemoryCollectContextGarbage(Dev, Runtime);
        return NT_SUCCESS(status) ?
            AgxkmdQueueMemoryMarkContextDestroyed(Runtime) : status;
    }
    if (transaction->state != NTASI_AGX_DEVCTRL_DESTROY_SENT)
        return STATUS_INVALID_DEVICE_STATE;

    for (uint32_t attempt = 0;
         attempt < AGXKMD_CONTEXT_DESTROY_POLL_LIMIT; attempt++) {
        bool acknowledged;

        KeMemoryBarrier();
        rc = ntasi_agx_devctrl_destroy_observe(
            &live, transaction, &acknowledged);
        if (rc != NTASI_AGX_OK)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        if (acknowledged) {
            status = AgxkmdQueueMemoryCollectContextGarbage(Dev, Runtime);
            return NT_SUCCESS(status) ?
                AgxkmdQueueMemoryMarkContextDestroyed(Runtime) : status;
        }
        KeStallExecutionProcessor(AGXKMD_RECOVERY_STALL_USEC);
    }

    /* Fail closed: QueueMemory remains Published/FirmwareObserved and the
     * deferred close retains this exact SENT transaction for another bounded
     * observation pass. No DVA or host allocation is retired here. */
    return STATUS_IO_TIMEOUT;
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
    NTSTATUS status;
    int rc;

    if (Dev == NULL || PipeType > NTASI_AGX_PIPE_COMPUTE ||
        WorkQueueDva == 0)
        return STATUS_INVALID_PARAMETER;
    NT_ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    status = AgxkmdRecoveryDrainFirmwareCacheFlush(Dev);
    if (!NT_SUCCESS(status))
        return status;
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
