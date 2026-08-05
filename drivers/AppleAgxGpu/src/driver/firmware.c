/* SPDX-License-Identifier: MIT */
/*
 * GPU firmware boot over the shared AppleRtkit runtime and the AGX-specific
 * UAT transport. The standard RTKit handshake, exact G14X/13.5 initdata and
 * channel graph, DeviceControl Initialize, application-endpoint start, INIT,
 * and doorbell sequence are live code. Every measured-resource mismatch and
 * protocol failure remains fail-closed; asynchronous firmware progress is
 * observed without blocking KMDF power-up.
 */

#include "agxkmd.h"

#define AGXKMD_SGX_FAULT_INFO_OFFSET 0x17030u

static NTSTATUS
AgxkmdRtkitStatusToNtStatus(int Status)
{
    switch (Status) {
    case NTASI_RTKIT_RUNTIME_OK:
        return STATUS_SUCCESS;
    case NTASI_RTKIT_RUNTIME_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case NTASI_RTKIT_RUNTIME_ERR_BUFFER:
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_ALLOCATE:
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_NO_SPACE:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_RTKIT_RUNTIME_ERR_VERSION:
        return STATUS_REVISION_MISMATCH;
    case NTASI_RTKIT_RUNTIME_ERR_PROTOCOL:
    case NTASI_RTKIT_RUNTIME_ERR_CRASHED:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    case NTASI_RTKIT_RUNTIME_ERR_STATE:
    case NTASI_AGX_RTKIT_TRANSPORT_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    default:
        return STATUS_UNSUCCESSFUL;
    }
}

static NTSTATUS
AgxkmdInitdataRelease(PAGXKMD_DEVICE_CONTEXT Dev)
{
    NTSTATUS result = STATUS_SUCCESS;
    uint32_t retained = 0;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    Dev->InitdataGraphReady = FALSE;
    for (uint32_t index = Dev->InitdataAllocationCount;
         index > 0; index--) {
        PAGXKMD_INITDATA_ALLOCATION record =
            &Dev->InitdataAllocations[index - 1u];
        NTSTATUS status;

        if (record->SecondaryMapped) {
            status = AgxkmdUatKernelUnmapPages(
                Dev, record->SecondaryDva, record->Backing.PageCount);
            if (NT_SUCCESS(status))
                record->SecondaryMapped = FALSE;
            else if (NT_SUCCESS(result))
                result = status;
        }
        if (record->PrimaryMapped) {
            status = AgxkmdUatKernelUnmapPages(
                Dev, record->PrimaryDva, record->Backing.PageCount);
            if (NT_SUCCESS(status))
                record->PrimaryMapped = FALSE;
            else if (NT_SUCCESS(result))
                result = status;
        }
        if (!record->PrimaryMapped && !record->SecondaryMapped &&
            record->Backing.Mdl != NULL) {
            AgxkmdKernelPagesRelease(&record->Backing);
            RtlZeroMemory(record, sizeof(*record));
        }
        if (record->Backing.Mdl != NULL && index > retained)
            retained = index;
    }
    Dev->InitdataAllocationCount = retained;
    if (retained == 0) {
        RtlZeroMemory(&Dev->InitdataPlan, sizeof(Dev->InitdataPlan));
        RtlZeroMemory(&Dev->InitdataAddresses,
                      sizeof(Dev->InitdataAddresses));
        Dev->InitdataPublishedToFirmware = FALSE;
        (VOID)InterlockedExchange(&Dev->DeviceControlInitPending, 0);
        Dev->DeviceControlInitExpected = 0;
    }
    return result;
}

static BOOLEAN
AgxkmdInitdataRecordReady(
    const struct ntasi_agx_initdata_allocation *Planned,
    PAGXKMD_INITDATA_ALLOCATION Record)
{
    BOOLEAN dual;
    SIZE_T expectedPages;

    if (Planned == NULL || Record == NULL || Planned->map_size == 0 ||
        (Planned->map_size & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
        Planned->dva == 0 ||
        (uint64_t)Planned->map_size > UINT64_MAX - Planned->dva)
        return FALSE;
    dual = Planned->access == NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL;
    if (dual && (Planned->secondary_dva == 0 ||
                 (uint64_t)Planned->map_size >
                     UINT64_MAX - Planned->secondary_dva))
        return FALSE;
    expectedPages = Planned->map_size / NTASI_AGX_UAT_PAGE_SIZE;
    if (expectedPages == 0 || Record->Backing.Mdl == NULL ||
        Record->Backing.CpuAddress == NULL ||
        Record->Backing.PhysicalPages == NULL ||
        Record->Backing.Size != Planned->map_size ||
        Record->Backing.PageCount != expectedPages ||
        Record->PrimaryDva != Planned->dva ||
        Record->SecondaryDva != Planned->secondary_dva ||
        !Record->PrimaryMapped || Record->SecondaryMapped != dual)
        return FALSE;
    return TRUE;
}

static BOOLEAN
AgxkmdInitdataSourceReady(PVOID Base, SIZE_T Length, SIZE_T Payload)
{
    return Base != NULL && Payload != 0 && Length >= Payload;
}

static NTSTATUS
AgxkmdInitdataQueueDeviceControlInitialize(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXKMD_INITDATA_ALLOCATION privateRecord;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    volatile LONG *readPointer;
    volatile LONG *writePointer;
    uint8_t *message;
    size_t messageLength;
    int rc;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    privateRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    sharedRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    if (privateRecord->Backing.CpuAddress == NULL ||
        privateRecord->Backing.Mdl == NULL ||
        sharedRecord->Backing.CpuAddress == NULL ||
        channel->ring_access != NTASI_AGX_INITDATA_CHANNEL_RING_PRIVATE ||
        channel->ring_offset > privateRecord->Backing.Size ||
        channel->ring_size > privateRecord->Backing.Size -
                                 channel->ring_offset ||
        channel->state_offset > sharedRecord->Backing.Size ||
        NTASI_AGX_CHANSTATE_WPTR + sizeof(*writePointer) >
            sharedRecord->Backing.Size - channel->state_offset)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    message = (uint8_t *)privateRecord->Backing.CpuAddress +
              channel->ring_offset;
    readPointer = (volatile LONG *)((uint8_t *)
        sharedRecord->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_RPTR);
    writePointer = (volatile LONG *)((uint8_t *)
        sharedRecord->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_WPTR);
    if (*readPointer != 0 || *writePointer != 0)
        return STATUS_INVALID_DEVICE_STATE;
    messageLength = channel->message_size;
    rc = ntasi_agx_pack_device_control_initialize(
        &ntasi_agx_ver_g14x, message, &messageLength);
    if (rc != NTASI_AGX_OK || messageLength != channel->message_size)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /* Cached TX bytes become visible before the release publication of the
     * shared write pointer, matching Asahi's TxChannel::put ordering. */
    KeFlushIoBuffers(privateRecord->Backing.Mdl, FALSE, TRUE);
    KeMemoryBarrier();
    /* The state allocation is noncached. Windows forbids InterlockedXxx on
     * noncached memory; this aligned 32-bit single-producer store is ordered
     * explicitly instead. */
    *writePointer = 1;
    KeMemoryBarrier();
    Dev->DeviceControlInitExpected = 1u;
    (VOID)InterlockedExchange(&Dev->DeviceControlInitPending, 1);
    return STATUS_SUCCESS;
}

/*
 * Capture the live firmware boundary before AgxkmdFirmwareBootFail() stops
 * ASC and tears down UAT/initdata. None of these reads mutates hardware: the
 * mailbox accesses are control-register reads (not FIFO receives), and all
 * other values are ordinary shared memory or read-only status registers.
 */
static VOID
AgxkmdCaptureFirmwareDiagnostics(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_initdata_g14x_v13_5_channel_layout *Layout,
    int LastServiceRc, uint32_t ApplicationMessages)
{
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    PAGXKMD_INITDATA_ALLOCATION privateRecord;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    PAGXKMD_INITDATA_ALLOCATION fwStatusRecord;
    struct ntasi_agx_initdata_fw_status *fwStatus;
    struct ntasi_rtkit_runtime *rtkit;
    volatile LONG *readPointer;
    volatile LONG *writePointer;
    uint8_t *message;

    if (Dev == NULL || Layout == NULL)
        return;
    channel = &Layout->channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    privateRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE];
    sharedRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    fwStatusRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS];

    if (privateRecord->Backing.CpuAddress != NULL &&
        channel->ring_offset <= privateRecord->Backing.Size &&
        sizeof(uint32_t) <=
            privateRecord->Backing.Size - channel->ring_offset) {
        message = (uint8_t *)privateRecord->Backing.CpuAddress +
                  channel->ring_offset;
        RtlCopyMemory(&Dev->StartTelemetry.devctrl_message0, message,
                      sizeof(Dev->StartTelemetry.devctrl_message0));
    }
    if (sharedRecord->Backing.CpuAddress != NULL &&
        channel->state_offset <= sharedRecord->Backing.Size &&
        NTASI_AGX_CHANSTATE_WPTR + sizeof(*writePointer) <=
            sharedRecord->Backing.Size - channel->state_offset) {
        readPointer = (volatile LONG *)((uint8_t *)
            sharedRecord->Backing.CpuAddress + channel->state_offset +
            NTASI_AGX_CHANSTATE_RPTR);
        writePointer = (volatile LONG *)((uint8_t *)
            sharedRecord->Backing.CpuAddress + channel->state_offset +
            NTASI_AGX_CHANSTATE_WPTR);
        KeMemoryBarrier();
        Dev->StartTelemetry.devctrl_rptr = (uint32_t)*readPointer;
        Dev->StartTelemetry.devctrl_wptr = (uint32_t)*writePointer;
    }

    Dev->StartTelemetry.initdata_root_dva =
        Dev->InitdataPlan.allocations[NTASI_AGX_INITDATA_ALLOC_ROOT].dva;
    Dev->StartTelemetry.devctrl_state_dva =
        Dev->InitdataPlan
            .allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].dva +
        channel->state_offset;
    Dev->StartTelemetry.devctrl_ring_dva =
        Dev->InitdataPlan
            .allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].dva +
        channel->ring_offset;
    if (Dev->UatTtbat != NULL) {
        Dev->StartTelemetry.uat_ttb0 = Dev->UatTtbat[0].ttb0;
        Dev->StartTelemetry.uat_ttb1 = Dev->UatTtbat[0].ttb1;
    }
    if (Dev->SgxBase != NULL &&
        AGXKMD_SGX_FAULT_INFO_OFFSET <= Dev->SgxLength &&
        sizeof(ULONG64) <=
            Dev->SgxLength - AGXKMD_SGX_FAULT_INFO_OFFSET)
        Dev->StartTelemetry.sgx_fault_info = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(Dev->SgxBase +
                                 AGXKMD_SGX_FAULT_INFO_OFFSET));

    if (Dev->AscCpuBase != NULL &&
        NTASI_ASC_CPU_STATUS <= Dev->AscCpuLength &&
        sizeof(ULONG) <= Dev->AscCpuLength - NTASI_ASC_CPU_STATUS) {
        Dev->StartTelemetry.asc_cpu_control = READ_REGISTER_ULONG(
            (volatile ULONG *)(Dev->AscCpuBase + NTASI_ASC_CPU_CONTROL));
        Dev->StartTelemetry.asc_cpu_status = READ_REGISTER_ULONG(
            (volatile ULONG *)(Dev->AscCpuBase + NTASI_ASC_CPU_STATUS));
    }
    if (Dev->AscMailboxBase != NULL && Dev->AscHw != NULL &&
        Dev->AscHw->i2a_control <= Dev->AscMailboxLength &&
        sizeof(ULONG) <=
            Dev->AscMailboxLength - Dev->AscHw->i2a_control &&
        Dev->AscHw->a2i_control <= Dev->AscMailboxLength &&
        sizeof(ULONG) <=
            Dev->AscMailboxLength - Dev->AscHw->a2i_control) {
        Dev->StartTelemetry.asc_a2i_control = READ_REGISTER_ULONG(
            (volatile ULONG *)(Dev->AscMailboxBase +
                               Dev->AscHw->a2i_control));
        Dev->StartTelemetry.asc_i2a_control = READ_REGISTER_ULONG(
            (volatile ULONG *)(Dev->AscMailboxBase +
                               Dev->AscHw->i2a_control));
    }

    fwStatus = (struct ntasi_agx_initdata_fw_status *)
        fwStatusRecord->Backing.CpuAddress;
    if (fwStatus != NULL &&
        fwStatusRecord->Backing.Size >= sizeof(*fwStatus)) {
        KeMemoryBarrier();
        Dev->StartTelemetry.fw_status_halt_count = fwStatus->halt_count;
        Dev->StartTelemetry.fw_status_halted = fwStatus->halted;
        Dev->StartTelemetry.fw_status_resume = fwStatus->resume;
        Dev->StartTelemetry.fw_status_unk40 = fwStatus->unk_40;
        Dev->StartTelemetry.fw_status_unk_ctr = fwStatus->unk_ctr;
    }

    rtkit = &Dev->RtkitTransport.rtkit;
    Dev->StartTelemetry.rtkit_last_rx_payload = rtkit->last_rx_payload;
    Dev->StartTelemetry.rtkit_last_tx_payload = rtkit->last_tx_payload;
    Dev->StartTelemetry.rtkit_last_rx_endpoint = rtkit->last_rx_endpoint;
    Dev->StartTelemetry.rtkit_last_tx_endpoint = rtkit->last_tx_endpoint;
    Dev->StartTelemetry.rtkit_messages_received = rtkit->messages_received;
    Dev->StartTelemetry.rtkit_messages_sent = rtkit->messages_sent;
    Dev->StartTelemetry.rtkit_boot_step = rtkit->boot_step;
    Dev->StartTelemetry.rtkit_crashed = rtkit->crashed ? 1u : 0u;
    Dev->StartTelemetry.devctrl_service_rc = LastServiceRc;
    Dev->StartTelemetry.devctrl_app_messages = ApplicationMessages;
}

NTSTATUS
AgxkmdFirmwareObserveDeviceControlInitialize(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    const struct ntasi_agx_initdata_channel_layout_entry *channel;
    volatile LONG *readPointer;
    volatile LONG *writePointer;
    LONG observed;
    LONG published;
    int rc;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Dev->DeviceControlInitPending, 0, 0) == 0)
        return Dev->DeviceControlInitExpected == 1u ?
            STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
    rc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    sharedRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];
    channel = &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];
    if (!Dev->InitdataGraphReady ||
        !Dev->InitdataPublishedToFirmware ||
        !sharedRecord->PrimaryMapped ||
        sharedRecord->Backing.CpuAddress == NULL ||
        sharedRecord->Backing.CacheType != MmNonCached ||
        channel->message_count < 2u ||
        channel->state_offset > sharedRecord->Backing.Size ||
        NTASI_AGX_CHANSTATE_RPTR + sizeof(*readPointer) >
            sharedRecord->Backing.Size - channel->state_offset ||
        NTASI_AGX_CHANSTATE_WPTR + sizeof(*writePointer) >
            sharedRecord->Backing.Size - channel->state_offset)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    readPointer = (volatile LONG *)((uint8_t *)
        sharedRecord->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_RPTR);
    writePointer = (volatile LONG *)((uint8_t *)
        sharedRecord->Backing.CpuAddress + channel->state_offset +
        NTASI_AGX_CHANSTATE_WPTR);

    observed = *readPointer;
    published = *writePointer;
    KeMemoryBarrier();
    Dev->StartTelemetry.devctrl_rptr = (uint32_t)observed;
    Dev->StartTelemetry.devctrl_wptr = (uint32_t)published;
    (VOID)InterlockedIncrement(
        (volatile LONG *)&Dev->StartTelemetry.devctrl_poll_count);

    if (observed < 0 || published < 0 ||
        observed >= (LONG)channel->message_count ||
        published >= (LONG)channel->message_count ||
        published != (LONG)Dev->DeviceControlInitExpected ||
        observed > published) {
        AgxkmdCaptureFirmwareDiagnostics(
            Dev, &layout, NTASI_RTKIT_RUNTIME_NO_MESSAGE, 0u);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    if (observed != (LONG)Dev->DeviceControlInitExpected)
        return STATUS_PENDING;

    if (InterlockedCompareExchange(
            &Dev->DeviceControlInitPending, 2, 1) == 1) {
        AgxkmdFirmwareStepReached(
            Dev, APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
                   "AppleAgxGpu: asynchronous DeviceControl Initialize "
                   "consumed at token %lu\n",
                   (ULONG)Dev->DeviceControlInitExpected);
        (VOID)InterlockedExchange(&Dev->DeviceControlInitPending, 0);
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdFirmwareKickSubmissionOperation(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_asc_transport oneAttempt;
    struct ntasi_asc_message message;
    enum ntasi_agx_transport_send_result result;
    int rc;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Dev->FirmwareBooted ||
        !Dev->InitdataPublishedToFirmware || !Dev->RtkitInitialized ||
        !Dev->AscCpuStarted || !ntasi_asc_cpu_running(&Dev->AscTransport))
        return STATUS_DEVICE_NOT_READY;

    message.endpoint = NTASI_AGX_EP_DOORBELL;
    message.payload =
        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW);
    /* The async submission worker owns AsyncWorkerLock, which is the shared
     * RTKit application-send boundary. Probe mailbox space once so no WDF lock
     * is held across a hidden poll loop; the caller owns the bounded retry. */
    oneAttempt = Dev->AscTransport;
    oneAttempt.poll_limit = 1u;
    rc = ntasi_asc_send(&oneAttempt, &message);
    result = ntasi_agx_transport_classify_apple_asc_send_result(rc);
    if (result == NTASI_AGX_TRANSPORT_SEND_ACCEPTED)
        return STATUS_SUCCESS;
    if (result == NTASI_AGX_TRANSPORT_SEND_PROVABLY_NOT_SENT)
        return STATUS_IO_TIMEOUT;
    return STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS
AgxkmdInitdataInstantiate(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_agx_initdata_root_verstamped *root;
    struct ntasi_agx_initdata_region_b_g14x *runtime;
    struct ntasi_agx_initdata_fw_status *fwStatus;
    NTSTATUS status = STATUS_SUCCESS;
    int rc;

    if (Dev == NULL || Dev->InitdataAllocationCount != 0 ||
        Dev->InitdataGraphReady || Dev->InitdataPublishedToFirmware)
        return STATUS_INVALID_DEVICE_STATE;
    rc = ntasi_agx_initdata_g14x_v13_5_plan_make(&Dev->InitdataPlan);
    if (rc == NTASI_AGX_INITDATA_G14X_V13_5_OK)
        rc = ntasi_agx_initdata_g14x_v13_5_plan_addresses(
            &Dev->InitdataPlan, &Dev->InitdataAddresses);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (uint32_t index = 0; index < NTASI_AGX_INITDATA_ALLOC_COUNT;
         index++) {
        const struct ntasi_agx_initdata_allocation *planned =
            &Dev->InitdataPlan.allocations[index];
        PAGXKMD_INITDATA_ALLOCATION record =
            &Dev->InitdataAllocations[index];
        AGXKMD_UAT_KERNEL_PROTECTION protection;
        BOOLEAN cached = FALSE;

        switch (planned->access) {
        case NTASI_AGX_INITDATA_ACCESS_FW_PRIVATE_RW:
            protection = AgxkmdUatKernelFwPrivateRw;
            cached = TRUE;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RW:
            protection = AgxkmdUatKernelFwSharedRw;
            break;
        case NTASI_AGX_INITDATA_ACCESS_FW_SHARED_RO:
            protection = AgxkmdUatKernelFwSharedRo;
            break;
        case NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL:
            protection = AgxkmdUatKernelGpuSharedRw;
            break;
        default:
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }

        status = AgxkmdKernelPagesAllocate(
            planned->map_size, cached, &record->Backing);
        if (!NT_SUCCESS(status))
            goto fail;
        record->PrimaryDva = planned->dva;
        record->SecondaryDva = planned->secondary_dva;
        Dev->InitdataAllocationCount = index + 1u;
        status = AgxkmdUatKernelMapPages(
            Dev, record->PrimaryDva, record->Backing.PhysicalPages,
            record->Backing.PageCount, protection);
        if (!NT_SUCCESS(status))
            goto fail;
        record->PrimaryMapped = TRUE;
        if (planned->access == NTASI_AGX_INITDATA_ACCESS_BUFFER_MGR_DUAL) {
            status = AgxkmdUatKernelMapPages(
                Dev, record->SecondaryDva, record->Backing.PhysicalPages,
                record->Backing.PageCount, AgxkmdUatKernelFwSharedRw);
            if (!NT_SUCCESS(status))
                goto fail;
            record->SecondaryMapped = TRUE;
        }
    }

    /* No pointer is consumed below until every allocation has its exact plan
     * size, page vector, MDL, and UAT alias state. This is defense in depth
     * around the fixed plan and prevents a partial/altered mapping from
     * becoming a DMA-visible initdata graph. */
    for (uint32_t index = 0; index < NTASI_AGX_INITDATA_ALLOC_COUNT;
         index++) {
        if (!AgxkmdInitdataRecordReady(
                &Dev->InitdataPlan.allocations[index],
                &Dev->InitdataAllocations[index])) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
    }
    if (!AgxkmdInitdataSourceReady(
            Dev->HwDataABase, Dev->HwDataALength,
            NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE) ||
        !AgxkmdInitdataSourceReady(
            Dev->HwDataBBase, Dev->HwDataBLength,
            NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE) ||
        !AgxkmdInitdataSourceReady(
            Dev->HwGlobalsBase, Dev->HwGlobalsLength,
            NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE)) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    rc = ntasi_agx_initdata_g14x_v13_5_handoff_validate(
        Dev->HwDataABase, Dev->HwDataALength, Dev->HwDataBBase,
        Dev->HwDataBLength, Dev->HwGlobalsBase, Dev->HwGlobalsLength, NULL);
    if (rc != NTASI_AGX_INITDATA_HANDOFF_OK) {
        /*
         * This is the EXPECTED stop on the current boot chain, and it must be
         * distinguishable from the dozen other paths in this function that
         * also end in STATUS_DEVICE_CONFIGURATION_ERROR. Without this line a
         * boot yields a bare start failure and cannot tell "reached the known
         * gate" from "died earlier for an unknown reason" -- which costs a
         * whole boot to re-diagnose.
         *
         * Mu publishes hw_data_a/hw_data_b/globals as ZERO-FILLED
         * EfiReservedMemoryType placeholders whenever the live ADT carries no
         * hw-data-a-base/hw-data-b-base/gpu-globals-base -- measured on 45
         * boots, and announced in _DSD as ntasp,preboot-handoff-present = 0.
         * rc == ERR_PLACEHOLDER (-2) means exactly that, and nothing else.
         *
         * rc == ERR_VARIANT (-4) is the other outcome and it is NOT benign:
         * m1n1 filled these pages with an initdata graph built for a different
         * GPU variant or firmware ABI. Reaching this point with -4 means the
         * two earlier gates were bypassed, because they check the same thing
         * before anything is powered.
         *
         * The fix is to publish the RIGHT blobs -- m1n1's
         * P_GPU_INITDATA_FILL, whose stamp this validates -- not to weaken
         * this gate.
         */
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: preboot initdata handoff rejected (rc=%d: -2 "
                   "placeholder, -3 stamp, -4 wrong variant/firmware, -5 "
                   "incoherent, -6 content): hwdata_a=%p hwdata_b=%p "
                   "globals=%p. rc=-2 with _DSD "
                   "ntasp,preboot-handoff-present=0 is the expected stop when "
                   "m1n1 did not publish the handoff.\n",
                   rc, Dev->HwDataABase, Dev->HwDataBBase, Dev->HwGlobalsBase);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    RtlCopyMemory(
        Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_A]
            .Backing.CpuAddress,
        Dev->HwDataABase, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_A_SIZE);
    RtlCopyMemory(
        Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_B]
            .Backing.CpuAddress,
        Dev->HwDataBBase, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE);
    RtlCopyMemory(
        Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS]
            .Backing.CpuAddress,
        Dev->HwGlobalsBase, NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE);
    {
        uint32_t *pendingSubmissions = NULL;

        rc = ntasi_agx_initdata_g14x_v13_5_pending_submissions(
            Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS]
                .Backing.CpuAddress,
            NTASI_AGX_INITDATA_G14X_V13_5_GLOBALS_SIZE,
            &pendingSubmissions);
        if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK ||
            pendingSubmissions == NULL || *pendingSubmissions != 0) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
    }

    root = (struct ntasi_agx_initdata_root_verstamped *)
        Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_ROOT]
            .Backing.CpuAddress;
    runtime = (struct ntasi_agx_initdata_region_b_g14x *)
        Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_RUNTIME_POINTERS]
            .Backing.CpuAddress;
    fwStatus = (struct ntasi_agx_initdata_fw_status *)
        Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS]
            .Backing.CpuAddress;
    rc = ntasi_agx_initdata_g14x_v13_5_build(
        root, runtime, &Dev->InitdataAddresses);
    if (rc == NTASI_AGX_INITDATA_G14X_V13_5_OK)
        rc = ntasi_agx_initdata_g14x_v13_5_channels_publish(
            runtime, fwStatus,
            Dev->InitdataPlan
                .allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].dva,
            Dev->InitdataPlan
                .allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_PRIVATE].data_size,
            Dev->InitdataPlan
                .allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].dva,
            Dev->InitdataPlan
                .allocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED].data_size);
    if (rc == NTASI_AGX_INITDATA_G14X_V13_5_OK)
        rc = ntasi_agx_initdata_g14x_v13_5_stats_frag_init(
            Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_STATS_FRAG]
                .Backing.CpuAddress,
            Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_STATS_FRAG]
                .Backing.Size);
    if (rc != NTASI_AGX_INITDATA_G14X_V13_5_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }
    status = AgxkmdInitdataQueueDeviceControlInitialize(Dev);
    if (!NT_SUCCESS(status))
        goto fail;

    for (uint32_t index = 0; index < Dev->InitdataAllocationCount; index++) {
        PAGXKMD_KERNEL_ALLOCATION backing =
            &Dev->InitdataAllocations[index].Backing;
        if (backing->CacheType == MmCached)
            /* Host-to-firmware DMA direction: FALSE is the Windows
             * memory-to-device cache writeback operation. */
            KeFlushIoBuffers(backing->Mdl, FALSE, TRUE);
    }
    KeMemoryBarrier();
    Dev->InitdataGraphReady = TRUE;
    return STATUS_SUCCESS;

fail:
    /* Keep every partial allocation reachable. FirmwareBootFail first stops
     * ASC/RTKit, then releases this graph in reverse ownership order. */
    return status;
}

static NTSTATUS
AgxkmdFirmwareBootFail(PAGXKMD_DEVICE_CONTEXT Dev, NTSTATUS Status,
                        PCSTR Stage)
{
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    NTSTATUS shutdownStatus;
    NTSTATUS uatStatus;
    NTSTATUS initdataStatus;
    NTSTATUS heapStatus;
    int layoutRc;

    /* Snapshot every live post-ASC failure, not just DeviceControl progress.
     * Cap-13 hardware proved that merely creating the WDF mailbox object can
     * move an otherwise-identical cold boot from KickFW back to the RTKit
     * handshake. Capture the runtime/ASC/UAT boundary before shutdown erases
     * the only evidence that distinguishes WAIT_HELLO, EPMAP, power, crash,
     * mailbox, and mapping failures. The helper is read-only and tolerates a
     * graph that was only partially instantiated. */
    layoutRc = ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout);
    if (layoutRc == NTASI_AGX_INITDATA_G14X_V13_5_OK)
        AgxkmdCaptureFirmwareDiagnostics(
            Dev, &layout, NTASI_RTKIT_RUNTIME_NO_MESSAGE, 0u);

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "AppleAgxGpu: firmware boot failed at %s: 0x%08lx\n",
               Stage, (ULONG)Status);
    Dev->FirmwareBooted = FALSE;

    /* ASC starts before context-0 UAT exists, and RTKit boot can allocate
     * firmware-owned buffers before INIT. Always prove the peer stopped and
     * release those buffers before tearing down anything it could address. */
    shutdownStatus = AgxkmdRtkitPlatformShutdown(Dev, FALSE);
    if (!NT_SUCCESS(shutdownStatus)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: RTKit/ASC recovery retained live state: "
                   "0x%08lx\n", (ULONG)shutdownStatus);
        return Status;
    }

    heapStatus = AgxkmdHeapRuntimeShutdown(Dev);
    if (!NT_SUCCESS(heapStatus)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: heap recovery retained live mappings: "
                   "0x%08lx\n", (ULONG)heapStatus);
        return Status;
    }
    initdataStatus = AgxkmdInitdataRelease(Dev);
    if (!NT_SUCCESS(initdataStatus)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: initdata recovery retained live mappings: "
                   "0x%08lx\n", (ULONG)initdataStatus);
        return Status;
    }

    if (Dev->KernelUatReady) {
        uatStatus = AgxkmdUatKernelShutdown(Dev);
        if (!NT_SUCCESS(uatStatus)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: context-0 teardown retained page "
                       "tables: 0x%08lx\n", (ULONG)uatStatus);
        }
    }
    return Status;
}

NTSTATUS
AgxkmdFirmwareBoot(PAGXKMD_DEVICE_CONTEXT Dev)
{
    NTSTATUS status;
    BOOLEAN completingBoot;
    struct ntasi_agx_handoff_stamp_v1 handoffStamp;
    int rc;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    Dev->FirmwareBooted = FALSE;
    (VOID)InterlockedExchange(&Dev->DeviceControlInitPending, 0);
    Dev->DeviceControlInitExpected = 0;
    RtlZeroMemory(&handoffStamp, sizeof(handoffStamp));

    /*
     * THE PLACEHOLDER GATE RUNS BEFORE ANY HARDWARE IS STARTED. DO NOT MOVE IT
     * BACK DOWN.
     *
     * The identical check inside AgxkmdInitdataInstantiate() is kept as
     * defence in depth, but it is reached only AFTER ASC-start, context-0 UAT
     * and RTKit-platform have all succeeded, i.e. after AscCpuStarted,
     * KernelUatReady and RtkitInitialized are set. AgxkmdEvtDeviceD0Entry()
     * only takes its documented fail-open path ("degrades to WARP", README.md
     * SS7) when all four of those flags are clear; with any of them still set
     * it returns the failure, and KMDF converts ANY EvtDeviceD0Entry failure
     * into a device START failure reported with the fixed status
     * STATUS_DEVICE_POWER_FAILURE (0xC000009E) -- see
     * FxPkgPnp::PnpEventHardwareAvailablePowerPolicyFailed() in
     * Windows-Driver-Frameworks, src/framework/shared/irphandlers/pnp/
     * pnpstatemachine.cpp, which calls
     * SetPendingPnpIrpStatus(STATUS_DEVICE_POWER_FAILURE) as a constant. The
     * real reason is erased, and Device Manager shows CM_PROB_FAILED_START
     * (0xA) with 0xC000009E.
     *
     * That is exactly what the 2026-07-31 boot produced. On this boot chain
     * the gate is not a rare error path, it is the GUARANTEED outcome: Mu's
     * live-hardware log for that boot reads "preboot handoff is ABSENT from
     * the live ADT; published hw_data_a/hw_data_b/globals are firmware-owned
     * EfiReservedMemoryType placeholders ..., zero-filled" and _DSD carries
     * ntasp,preboot-handoff-present = 0. Firmware documents the intended
     * outcome as "the driver's blob validator will reject them and stop, which
     * is the intended, non-destructive outcome" -- which is only true if the
     * rejection happens where fail-open still applies.
     *
     * Checking here makes that true, and is strictly safer than checking
     * later: when the driver already knows it cannot supply initdata it never
     * starts the ASC CPU, never builds context-0 UAT, and never hands the
     * firmware peer a DMA-capable mapping it would then have to prove it took
     * back. The gate itself is NOT weakened -- an all-zero payload is still
     * rejected; it is only detected earlier.
     */
    rc = ntasi_agx_initdata_g14x_v13_5_handoff_validate(
        Dev->HwDataABase, Dev->HwDataALength, Dev->HwDataBBase,
        Dev->HwDataBLength, Dev->HwGlobalsBase, Dev->HwGlobalsLength,
        &handoffStamp);
    if (rc != NTASI_AGX_INITDATA_HANDOFF_OK) {
        /*
         * rc distinguishes the two outcomes that must never be conflated:
         *
         *   -2 PLACEHOLDER  Mu's zero-filled pages, exactly as _DSD's
         *                   ntasp,preboot-handoff-present=0 advertises. The
         *                   expected stop when m1n1 did not run the handoff.
         *   -4 VARIANT      m1n1 DID fill these pages, and stamped them as an
         *                   initdata graph this binary was not built for
         *                   (wrong GPU variant, firmware ABI, generator ABI or
         *                   payload lengths). Starting the ASC on that graph
         *                   is the unrecoverable-firmware-crash case. It is
         *                   caught HERE, before anything is powered, and the
         *                   right response is to fix the pairing, never to
         *                   weaken this check.
         *   -3/-5/-6       a stamp that is absent/corrupt, three apertures
         *                   from different runs, or payload bytes that do not
         *                   match their own CRC32.
         */
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: preboot initdata handoff rejected before ASC "
                   "start (rc=%d: -2 placeholder, -3 stamp, -4 wrong "
                   "variant/firmware, -5 incoherent, -6 content): "
                   "hwdata_a=%p/0x%Ix hwdata_b=%p/0x%Ix globals=%p/0x%Ix. "
                   "rc=-2 with _DSD ntasp,preboot-handoff-present=0 is the "
                   "expected stop when m1n1 did not publish the handoff. "
                   "rc=-4 means m1n1 published initdata for the WRONG GPU "
                   "variant or firmware version; do not weaken this gate. No "
                   "hardware was started; the device starts without firmware "
                   "and Windows keeps rendering on WARP.\n",
                   rc, Dev->HwDataABase, Dev->HwDataALength, Dev->HwDataBBase,
                   Dev->HwDataBLength, Dev->HwGlobalsBase,
                   Dev->HwGlobalsLength);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleAgxGpu: preboot initdata handoff IDENTIFIED: generator "
               "abi %u arm %u, chip 0x%x gen %u variant %c core %u rev %u, "
               "%u cores, firmware ABI %u.%u, payload 0x%x/0x%x/0x%x crc "
               "0x%08x/0x%08x/0x%08x\n",
               handoffStamp.generator_abi, handoffStamp.builder_arm,
               handoffStamp.chip_id, handoffStamp.gpu_gen,
               (char)handoffStamp.gpu_variant, handoffStamp.gpu_core,
               handoffStamp.gpu_rev_id, handoffStamp.num_cores,
               handoffStamp.firmware_compat_maj,
               handoffStamp.firmware_compat_min, handoffStamp.hwdata_a_size,
               handoffStamp.hwdata_b_size, handoffStamp.globals_size,
               handoffStamp.hwdata_a_crc32, handoffStamp.hwdata_b_crc32,
               handoffStamp.globals_crc32);
    AgxkmdFirmwareStepReached(Dev,
                              APPLE_AGX_GPU_FW_STEP_CALIBRATION_ACCEPTED);

    /*
     * THE MAILBOX INTERRUPT AND A *COMPLETED* BOOT ARE ONE OWNERSHIP UNIT.
     *
     * 0.7.0.0 creates the WDFINTERRUPT in EvtDevicePrepareHardware and only
     * when the mailbox is genuinely serviceable, so that a fail-open start
     * never leaves AIC line 1146 connected to a powered-down ASC (see
     * device.c). The converse must hold too: finishing the boot with no
     * interrupt object means firmware would post I2A messages that nothing
     * ever drains, and the ASC-v4 mailbox has no ack register other than the
     * drain -- the level line would assert and stay asserted forever.
     *
     * THE BOUNDARY IS THE COMPLETE BOOT PATH, NOT THE ASC START. The path
     * through KickFW is synchronous, but DeviceControl Initialize consumption
     * is not: current Asahi returns immediately and lets firmware advance the
     * ring while the interrupt path is live. FirmwareBooted is therefore set
     * after KickFW, and the passive mailbox path observes the final token.
     * A run whose AgxMaxFirmwareStep stops short of DEVCTRL_INITIALIZED still
     * never wants an interrupt object; PrepareHardware omits it and that run
     * can fail open without connecting AIC line 1146 to an unowned peer.
     *
     * PrepareHardware evaluates the identical two-part predicate (the
     * calibration validator above plus this gate query), so on any coherent
     * boot both are true or both are false; this test is what makes that a
     * checked invariant instead of a comment.
     */
    completingBoot = ntasi_agx_start_stage_gate_allows(
        &Dev->FirmwareStepGate,
        (uint32_t)APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED);
    if (completingBoot && Dev->MailboxInterrupt == NULL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: refusing to complete firmware boot with no "
                   "mailbox interrupt object; nothing would ever drain I2A "
                   "and the level line could not be deasserted. No hardware "
                   "was started.\n");
        return STATUS_DEVICE_NOT_READY;
    }

    /*
     * NOTHING HAS BEEN STARTED YET, so this gated stop may return directly.
     * Every gated stop AFTER this point goes through AgxkmdFirmwareBootFail()
     * instead, because from ASC-start onward there is a live coprocessor peer
     * and only that path proves it stopped (rtkit.c: ntasi_asc_cpu_stop plus a
     * CPU-control readback, which needs no mailbox and no interrupt).
     */
    if (!AgxkmdFirmwareStepAllowed(Dev, APPLE_AGX_GPU_FW_STEP_ASC_STARTED))
        return STATUS_NOT_SUPPORTED;

    status = AgxkmdRtkitPlatformStartAsc(Dev);
    if (!NT_SUCCESS(status) && Dev->AscCpuStarted)
        return AgxkmdFirmwareBootFail(Dev, status, "ASC-start");
    if (!NT_SUCCESS(status))
        return status;
    AgxkmdFirmwareStepReached(Dev, APPLE_AGX_GPU_FW_STEP_ASC_STARTED);

    if (!AgxkmdFirmwareStepAllowed(Dev,
                                   APPLE_AGX_GPU_FW_STEP_KERNEL_UAT_READY))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:context-0-UAT");
    status = AgxkmdUatKernelInitialize(
        Dev, Dev->KernelTtbr1Va, Dev->KernelTtbr1Pa,
        Dev->KernelTtbr1Length);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "context-0-UAT");
    AgxkmdFirmwareStepReached(Dev, APPLE_AGX_GPU_FW_STEP_KERNEL_UAT_READY);

    if (!AgxkmdFirmwareStepAllowed(
            Dev, APPLE_AGX_GPU_FW_STEP_RTKIT_PLATFORM_READY))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:RTKit-platform");
    status = AgxkmdRtkitPlatformInitialize(Dev);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "RTKit-platform");
    AgxkmdFirmwareStepReached(Dev,
                              APPLE_AGX_GPU_FW_STEP_RTKIT_PLATFORM_READY);

    /* Current Asahi publishes every channel and queues DeviceControl
     * Initialize before starting RTKit and transferring initdata ownership. */
    if (!AgxkmdFirmwareStepAllowed(Dev,
                                   APPLE_AGX_GPU_FW_STEP_INITDATA_BUILT))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:initdata-instantiate");
    status = AgxkmdInitdataInstantiate(Dev);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "initdata-instantiate");
    AgxkmdFirmwareStepReached(Dev, APPLE_AGX_GPU_FW_STEP_INITDATA_BUILT);

    if (!AgxkmdFirmwareStepAllowed(Dev,
                                   APPLE_AGX_GPU_FW_STEP_HEAP_RUNTIME_READY))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:heap-runtime");
    status = AgxkmdHeapRuntimeInitialize(Dev);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "heap-runtime");
    AgxkmdFirmwareStepReached(Dev,
                              APPLE_AGX_GPU_FW_STEP_HEAP_RUNTIME_READY);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_TRACE_LEVEL,
               "AppleAgxGpu: complete G14X/V13.5 initdata root DVA "
               "0x%llx\n",
               Dev->InitdataPlan
                   .allocations[NTASI_AGX_INITDATA_ALLOC_ROOT].dva);

    if (!AgxkmdFirmwareStepAllowed(Dev, APPLE_AGX_GPU_FW_STEP_RTKIT_BOOTED))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:RTKit-boot");
    rc = ntasi_agx_rtkit_transport_boot(&Dev->RtkitTransport);
    status = AgxkmdRtkitStatusToNtStatus(rc);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "RTKit-boot");
    AgxkmdFirmwareStepReached(Dev, APPLE_AGX_GPU_FW_STEP_RTKIT_BOOTED);

    /* Keep AFR/GFX forced ACTIVE until HELLO, EPMAP and the RTKit power
     * handshake prove that ASC is executing. Enabling auto-PM immediately
     * after the RUN write recreates the measured J414s race where GFX drops
     * to PWRGATE before the core fetches. Once RTKit is live, restore Linux's
     * child-before-parent hardware-managed policy. */
    status = AgxkmdPowerEnableAuto(Dev);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "PMGR-auto-enable");

    if (!AgxkmdFirmwareStepAllowed(
            Dev, APPLE_AGX_GPU_FW_STEP_GFX_ENDPOINT_STARTED))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:GFX-endpoint");
    rc = ntasi_agx_rtkit_transport_start_endpoint(
        &Dev->RtkitTransport, NTASI_AGX_EP_FIRMWARE);
    status = AgxkmdRtkitStatusToNtStatus(rc);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "GFX-endpoint");
    AgxkmdFirmwareStepReached(Dev,
                              APPLE_AGX_GPU_FW_STEP_GFX_ENDPOINT_STARTED);

    if (!AgxkmdFirmwareStepAllowed(
            Dev, APPLE_AGX_GPU_FW_STEP_DOORBELL_ENDPOINT_STARTED))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:doorbell-endpoint");
    rc = ntasi_agx_rtkit_transport_start_endpoint(
        &Dev->RtkitTransport, NTASI_AGX_EP_DOORBELL);
    status = AgxkmdRtkitStatusToNtStatus(rc);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "doorbell-endpoint");
    AgxkmdFirmwareStepReached(
        Dev, APPLE_AGX_GPU_FW_STEP_DOORBELL_ENDPOINT_STARTED);

    /*
     * THE LAST STOP BEFORE FIRMWARE OWNS THE GRAPH. Gating here leaves the
     * whole initdata graph built, mapped and verifiable with the RTKit
     * handshake complete, and firmware still unable to touch any of it.
     */
    if (!AgxkmdFirmwareStepAllowed(Dev, APPLE_AGX_GPU_FW_STEP_INIT_SENT))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:GFX-INIT");
    rc = ntasi_agx_rtkit_transport_send(
        &Dev->RtkitTransport, NTASI_AGX_EP_FIRMWARE,
        ntasi_agx_msg_init(
            Dev->InitdataPlan
                .allocations[NTASI_AGX_INITDATA_ALLOC_ROOT].dva));
    status = AgxkmdRtkitStatusToNtStatus(rc);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "GFX-INIT");
    /* INIT is the ownership-transfer boundary. Every failure after this
     * point must quiesce RTKit before initdata pages can be unmapped. */
    Dev->InitdataPublishedToFirmware = TRUE;
    AgxkmdFirmwareStepReached(Dev, APPLE_AGX_GPU_FW_STEP_INIT_SENT);

    if (!AgxkmdFirmwareStepAllowed(
            Dev, APPLE_AGX_GPU_FW_STEP_DEVCTRL_DOORBELL_SENT))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:DevCtrl-doorbell");
    rc = ntasi_agx_rtkit_transport_send(
        &Dev->RtkitTransport, NTASI_AGX_EP_DOORBELL,
        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_DEVCTRL));
    status = AgxkmdRtkitStatusToNtStatus(rc);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "DevCtrl-doorbell");
    AgxkmdFirmwareStepReached(Dev,
                              APPLE_AGX_GPU_FW_STEP_DEVCTRL_DOORBELL_SENT);

    if (!AgxkmdFirmwareStepAllowed(
            Dev, APPLE_AGX_GPU_FW_STEP_KICKFW_DOORBELL_SENT))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:KickFW-doorbell");
    rc = ntasi_agx_rtkit_transport_send(
        &Dev->RtkitTransport, NTASI_AGX_EP_DOORBELL,
        ntasi_agx_msg_doorbell(NTASI_AGX_DOORBELL_KICKFW));
    status = AgxkmdRtkitStatusToNtStatus(rc);
    if (!NT_SUCCESS(status))
        return AgxkmdFirmwareBootFail(Dev, status, "KickFW-doorbell");
    AgxkmdFirmwareStepReached(Dev,
                              APPLE_AGX_GPU_FW_STEP_KICKFW_DOORBELL_SENT);

    if (!AgxkmdFirmwareStepAllowed(
            Dev, APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED))
        return AgxkmdFirmwareBootFail(Dev, STATUS_NOT_SUPPORTED,
                                      "step-gate:DevCtrl-initialize");

    /* Current Linux Asahi returns from GPU-manager init immediately after
     * KickFW.  DeviceControl Initialize consumption is asynchronous and may
     * occur only after the host interrupt path is live.  Observe once without
     * polling; the mailbox work item, settle timer, and first hardware
     * recovery paths recheck the exact token as diagnostic progress. */
    status = AgxkmdFirmwareObserveDeviceControlInitialize(Dev);
    if (status != STATUS_SUCCESS && status != STATUS_PENDING)
        return AgxkmdFirmwareBootFail(Dev, status,
                                      "DevCtrl-initialize-observe");
    Dev->FirmwareBooted = TRUE;
    return STATUS_SUCCESS;
}

VOID
AgxkmdFirmwareShutdown(PAGXKMD_DEVICE_CONTEXT Dev)
{
    NTSTATUS status;
    NTSTATUS uatStatus;

    if (Dev == NULL)
        return;
    Dev->FirmwareBooted = FALSE;
    if (Dev->AscCpuStarted || Dev->RtkitInitialized) {
        status = AgxkmdRtkitPlatformShutdown(
            Dev, Dev->RtkitTransport.rtkit.booted ? TRUE : FALSE);
        if (!NT_SUCCESS(status)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: firmware shutdown retained live RTKit "
                       "resources: 0x%08lx\n", (ULONG)status);
            return;
        }
    }
    status = AgxkmdHeapRuntimeShutdown(Dev);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware shutdown retained heap mappings: "
                   "0x%08lx\n", (ULONG)status);
        return;
    }
    status = AgxkmdInitdataRelease(Dev);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware shutdown retained initdata "
                   "mappings: 0x%08lx\n", (ULONG)status);
        return;
    }
    if (Dev->KernelUatReady) {
        uatStatus = AgxkmdUatKernelShutdown(Dev);
        if (!NT_SUCCESS(uatStatus)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: firmware shutdown retained context-0 "
                       "page tables: 0x%08lx\n", (ULONG)uatStatus);
        }
    }
}
