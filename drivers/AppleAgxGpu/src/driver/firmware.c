/* Copyright (c) 2026 Aurora Silicon */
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

/* G14X moved the fault registers: FAULT_INFO 0xd8c0, FAULT_ADDR 0xd8c8
 * (Asahi regs.rs:46-47). 0x17030 is the pre-G14X offset -- reading it on
 * T6020 returns nothing, which is why every fault so far has looked empty. */
#define AGXKMD_SGX_FAULT_INFO_OFFSET 0xd8c0u
#define AGXKMD_SGX_FAULT_ADDR_OFFSET 0xd8c8u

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

/*
 * Unmap every live io_mappings / SGX SRAM UAT alias, newest first. Runs
 * wherever AgxkmdInitdataRelease() runs and with the same retain-on-failure
 * discipline: AgxkmdUatKernelShutdown() refuses while KernelMappingCount is
 * nonzero, so leaving one of these mapped must keep its record so a retry
 * can find it.
 */
static NTSTATUS
AgxkmdMmioMappingsRelease(PAGXKMD_DEVICE_CONTEXT Dev)
{
    NTSTATUS result = STATUS_SUCCESS;
    uint32_t live = 0;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    for (uint32_t index = RTL_NUMBER_OF(Dev->MmioMappings); index > 0;
         index--) {
        PAGXKMD_MMIO_MAPPING record = &Dev->MmioMappings[index - 1u];
        NTSTATUS status;

        if (!record->InUse)
            continue;
        status = AgxkmdUatKernelUnmapPages(Dev, record->Dva,
                                           record->PageCount);
        if (NT_SUCCESS(status)) {
            RtlZeroMemory(record, sizeof(*record));
        } else {
            live++;
            if (NT_SUCCESS(result))
                result = status;
        }
    }
    Dev->MmioMappingCount = live;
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
/*
 * Sample the four firmware-to-host channel watermarks (AXGT v7) plus the
 * DeviceControl pointers and the live RTKit transport counters, into the
 * telemetry record.
 *
 * SAFE ANY TIME AFTER THE INITDATA GRAPH IS LIVE, INCLUDING WHILE FIRMWARE
 * OWNS IT: every read is a plain load from the already-mapped shared
 * UNCACHED channel mapping at a bounded offset, or a driver-owned struct
 * field. No register is touched, nothing is written that firmware reads.
 *
 * WHY THIS IS CALLABLE FROM THE DIAG QUERY. Until 0.11.0.0 these fields
 * were sampled ONLY in the pre-cleanup failure snapshot, so a SUCCESSFUL
 * boot published them as zero with chan_watermarks_sampled = 0 -- correctly
 * decoded as NOT SAMPLED, and therefore useless for the one question that
 * matters after a vkcompute run: did firmware post an Event? Sampling here
 * and republishing from the diag-query ioctl turns chan_event_wptr into a
 * post-run measurement: run the workload, run the query tool, read the
 * record. The io_mappings-era prediction also becomes testable post-fix:
 * a booted firmware that logs at all moves the FWLOG wptr off 0.
 */
VOID
AgxkmdTelemetrySampleRxWatermarks(PAGXKMD_DEVICE_CONTEXT Dev)
{
    static const struct {
        uint32_t channelIndex;
        uint32_t sampledBit;
        size_t rptrField;
        size_t wptrField;
    } rxChannels[] = {
        { NTASI_AGX_INITDATA_CHAN_EVENT,
          APPLE_AGX_GPU_CHAN_SAMPLED_EVENT,
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_event_rptr),
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_event_wptr) },
        { NTASI_AGX_INITDATA_CHAN_FWLOG,
          APPLE_AGX_GPU_CHAN_SAMPLED_FWLOG,
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_fwlog_rptr),
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_fwlog_wptr) },
        { NTASI_AGX_INITDATA_CHAN_KTRACE,
          APPLE_AGX_GPU_CHAN_SAMPLED_KTRACE,
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_ktrace_rptr),
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_ktrace_wptr) },
        { NTASI_AGX_INITDATA_CHAN_STATS,
          APPLE_AGX_GPU_CHAN_SAMPLED_STATS,
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_stats_rptr),
          offsetof(struct apple_agx_gpu_start_telemetry_v1,
                   chan_stats_wptr) },
    };
    struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
    PAGXKMD_INITDATA_ALLOCATION sharedRecord;
    struct ntasi_rtkit_runtime *rtkit;

    if (Dev == NULL || !Dev->InitdataGraphReady)
        return;
    /* Same fail-closed IRQL rule as AgxkmdPublishStartTelemetry: every read
     * below is nonpaged and would survive DISPATCH, but a caller that is
     * above PASSIVE is already outside this function's contract and the
     * next person to extend it must not inherit a latent 0xD1. Refuse and
     * say so; a skipped sample leaves the sampled bits clear, which the
     * decoder already reports as NOT SAMPLED rather than as zeros. */
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: RX watermark sample refused at IRQL %u, "
                   "not PASSIVE_LEVEL. THIS IS A DRIVER DEFECT.\n",
                   (ULONG)KeGetCurrentIrql());
        return;
    }
    if (ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) !=
        NTASI_AGX_INITDATA_G14X_V13_5_OK)
        return;
    sharedRecord =
        &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];

    for (uint32_t i = 0; i < RTL_NUMBER_OF(rxChannels); i++) {
        const struct ntasi_agx_initdata_channel_layout_entry *rx =
            &layout.channels[rxChannels[i].channelIndex];
        uint32_t *rptrOut = (uint32_t *)((uint8_t *)&Dev->StartTelemetry +
                                         rxChannels[i].rptrField);
        uint32_t *wptrOut = (uint32_t *)((uint8_t *)&Dev->StartTelemetry +
                                         rxChannels[i].wptrField);

        if (sharedRecord->Backing.CpuAddress == NULL ||
            rx->state_offset > sharedRecord->Backing.Size ||
            NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) >
                sharedRecord->Backing.Size - rx->state_offset)
            continue;
        KeMemoryBarrier();
        *rptrOut = *(volatile uint32_t *)((uint8_t *)
            sharedRecord->Backing.CpuAddress + rx->state_offset +
            NTASI_AGX_CHANSTATE_RPTR);
        *wptrOut = *(volatile uint32_t *)((uint8_t *)
            sharedRecord->Backing.CpuAddress + rx->state_offset +
            NTASI_AGX_CHANSTATE_WPTR);
        Dev->StartTelemetry.chan_watermarks_sampled |=
            rxChannels[i].sampledBit;
    }

    /* DeviceControl pointers, re-read live rather than left at whatever
     * the boot path last observed. Same shared-mapping contract. */
    {
        const struct ntasi_agx_initdata_channel_layout_entry *devctrl =
            &layout.channels[NTASI_AGX_INITDATA_CHAN_DEVCTRL];

        if (sharedRecord->Backing.CpuAddress != NULL &&
            devctrl->state_offset <= sharedRecord->Backing.Size &&
            NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) <=
                sharedRecord->Backing.Size - devctrl->state_offset) {
            KeMemoryBarrier();
            Dev->StartTelemetry.devctrl_rptr = *(volatile uint32_t *)(
                (uint8_t *)sharedRecord->Backing.CpuAddress +
                devctrl->state_offset + NTASI_AGX_CHANSTATE_RPTR);
            Dev->StartTelemetry.devctrl_wptr = *(volatile uint32_t *)(
                (uint8_t *)sharedRecord->Backing.CpuAddress +
                devctrl->state_offset + NTASI_AGX_CHANSTATE_WPTR);
        }
    }

    /* Live RTKit transport counters -- driver-owned plain fields. Without
     * this a post-run capture shows the v5 zeros from boot-time and reads
     * as "no traffic" when the truth is "never sampled". */
    rtkit = &Dev->RtkitTransport.rtkit;
    Dev->StartTelemetry.rtkit_last_rx_payload = rtkit->last_rx_payload;
    Dev->StartTelemetry.rtkit_last_tx_payload = rtkit->last_tx_payload;
    Dev->StartTelemetry.rtkit_last_rx_endpoint = rtkit->last_rx_endpoint;
    Dev->StartTelemetry.rtkit_last_tx_endpoint = rtkit->last_tx_endpoint;
    Dev->StartTelemetry.rtkit_messages_received = rtkit->messages_received;
    Dev->StartTelemetry.rtkit_messages_sent = rtkit->messages_sent;
    Dev->StartTelemetry.rtkit_boot_step = rtkit->boot_step;
    Dev->StartTelemetry.rtkit_crashed = rtkit->crashed ? 1u : 0u;
}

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

    /* The four firmware-to-host channels' watermarks (AXGT v7). */
    AgxkmdTelemetrySampleRxWatermarks(Dev);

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

/*
 * Fill HwDataB.io_mappings and HwDataB.sgx_sram_ptr in the COPIED blob.
 *
 * WHY THIS EXISTS. Neither m1n1's builder (rust initdata.rs writes neither
 * field) nor the verbatim RtlCopyMemory above this call populates them, and
 * firmware needs these register apertures -- SGX, MCache, PMGR-side blocks
 * -- the moment it acts on GFX INIT. The measured signature of leaving
 * them zero is exactly the KickFW stall: RTKit handshake completes
 * (ASC-local, touches no GPU register), firmware reports healthy, and no
 * channel is ever consumed (devctrl rptr pinned at 0).
 *
 * Mirrors Asahi gpu.rs:942-1000 (iomap) and gpu.rs:584-603 (SRAM): per
 * present entry, allocate GPU VA from IOVA_KERN_MMIO_RANGE with a bump
 * allocator, map every physical bank Device-memattr through the kernel
 * UAT at consecutive VAs, and write {phys, va + page_offset, total,
 * element, rw} into the copied blob. The SRAM is mapped with the
 * firmware-shared UNCACHED protection at an MMIO-range VA and its VA
 * stored in sgx_sram_ptr.
 *
 * THE PRECHECK IS LOAD-BEARING. The +0x640/+0x960 offsets are derived
 * field arithmetic (agx_hwdata_iomap.h documents the derivation); writing
 * 25 slots at a wrong offset would corrupt whatever actually lives there.
 * ntasi_agx_iomap_blob_precheck() measures the blob first -- chip_id
 * 0x6020 immediately after the write window, window all-zero -- and this
 * function refuses to write anything if the measurement disagrees. That
 * refusal is a DISTINCT, loud stop: it means the derived HwDataB layout is
 * wrong and the AXGT v7 probe windows must be read before anyone tries
 * again.
 */
static NTSTATUS
AgxkmdInitdataIoMappingsPopulate(PAGXKMD_DEVICE_CONTEXT Dev)
{
    struct ntasi_agx_iomap_entry entries[NTASI_AGX_IOMAP_MAX_ENTRIES];
    uint64_t *pages = NULL;
    SIZE_T maxPages = 0;
    PVOID blob;
    uint64_t nextDva = NTASI_AGX_IOMAP_IOVA_MMIO_START;
    uint32_t count = 0;
    uint32_t observedChip = 0;
    uint32_t nonzeroBytes = 0;
    uint32_t recordIndex = 0;
    enum ntasi_agx_iomap_status rc;
    NTSTATUS status;

    if (Dev == NULL || Dev->MmioMappingCount != 0)
        return STATUS_INVALID_DEVICE_STATE;
    blob = Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_B]
               .Backing.CpuAddress;
    if (blob == NULL)
        return STATUS_INVALID_DEVICE_STATE;

    rc = ntasi_agx_iomap_blob_precheck(
        blob, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE,
        AGXKMD_CHIP_ID_T6020, &observedChip, &nonzeroBytes);
    if (rc != NTASI_AGX_IOMAP_OK) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: HwDataB io_mappings precheck REFUSED (%s): "
                   "chip@0x968=0x%x (want 0x%x), nonzero[0x640,0x968)=%u. "
                   "The derived blob layout does not describe this blob; "
                   "NOTHING was written. Read the AXGT v7 probe windows "
                   "before changing anything.\n",
                   ntasi_agx_iomap_status_name(rc), observedChip,
                   AGXKMD_CHIP_ID_T6020, nonzeroBytes);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    rc = ntasi_agx_iomap_build(AGXKMD_CHIP_ID_T6020, 13u, 5u, entries,
                               RTL_NUMBER_OF(entries), &count);
    if (rc != NTASI_AGX_IOMAP_OK || count != NTASI_AGX_IOMAP_MAX_ENTRIES) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: io_mappings table build failed (%s, "
                   "count=%u)\n", ntasi_agx_iomap_status_name(rc), count);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (uint32_t i = 0; i < count; i++) {
        uint64_t span = 0;

        if (!entries[i].present)
            continue;
        if (ntasi_agx_iomap_va_span(&entries[i], &span) !=
            NTASI_AGX_IOMAP_OK)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (span / NTASI_AGX_UAT_PAGE_SIZE > maxPages)
            maxPages = span / NTASI_AGX_UAT_PAGE_SIZE;
    }
    if (maxPages == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    pages = (uint64_t *)ExAllocatePool2(POOL_FLAG_PAGED,
                                        maxPages * sizeof(*pages),
                                        AGXKMD_MMIO_PAGES_POOL_TAG);
    if (pages == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    for (uint32_t i = 0; i < count; i++) {
        uint64_t span = 0;
        SIZE_T pageCount = 0;
        uint64_t entryOffset = 0;

        if (!entries[i].present)
            continue;
        if (ntasi_agx_iomap_va_span(&entries[i], &span) !=
                NTASI_AGX_IOMAP_OK ||
            span == 0 || nextDva + span > NTASI_AGX_IOMAP_IOVA_MMIO_END) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        for (uint32_t bank = 0; bank < entries[i].bank_count; bank++) {
            uint64_t mapPhys = 0, mapSize = 0, vaOffset = 0;

            if (ntasi_agx_iomap_bank_request(&entries[i], bank, &mapPhys,
                                             &mapSize, &vaOffset) !=
                NTASI_AGX_IOMAP_OK) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto fail;
            }
            if (bank == 0)
                entryOffset = entries[i].bank_count == 1u ? vaOffset : 0;
            for (uint64_t page = 0; page < mapSize / NTASI_AGX_UAT_PAGE_SIZE;
                 page++) {
                if (pageCount >= maxPages) {
                    status = STATUS_DEVICE_CONFIGURATION_ERROR;
                    goto fail;
                }
                pages[pageCount++] =
                    mapPhys + page * NTASI_AGX_UAT_PAGE_SIZE;
            }
        }
        status = AgxkmdUatKernelMapPages(
            Dev, nextDva, pages, pageCount,
            entries[i].readwrite != 0 ? AgxkmdUatKernelFwMmioRw
                                      : AgxkmdUatKernelFwMmioRo);
        if (!NT_SUCCESS(status)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: io_mappings slot %u (%s) UAT map "
                       "failed: 0x%08lx\n", i,
                       entries[i].name != NULL ? entries[i].name : "?",
                       (ULONG)status);
            goto fail;
        }
        Dev->MmioMappings[recordIndex].InUse = TRUE;
        Dev->MmioMappings[recordIndex].Dva = nextDva;
        Dev->MmioMappings[recordIndex].PageCount = pageCount;
        recordIndex++;
        Dev->MmioMappingCount = recordIndex;
        entries[i].virt_addr = nextDva + entryOffset;
        nextDva += span;
    }

    rc = ntasi_agx_iomap_blob_write(
        blob, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE, entries, count);
    if (rc != NTASI_AGX_IOMAP_OK) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto fail;
    }

    /* SGX SRAM (Asahi gpu.rs:584-603, V >= 13.0B4): shared-uncached PTE
     * bits at an MMIO-range VA, VA stored in sgx_sram_ptr. */
    {
        SIZE_T sramPages =
            (SIZE_T)(NTASI_AGX_IOMAP_T602X_SRAM_SIZE /
                     NTASI_AGX_UAT_PAGE_SIZE);

        if (sramPages == 0 || sramPages > maxPages ||
            nextDva + NTASI_AGX_IOMAP_T602X_SRAM_SIZE >
                NTASI_AGX_IOMAP_IOVA_MMIO_END) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
        for (SIZE_T page = 0; page < sramPages; page++)
            pages[page] = NTASI_AGX_IOMAP_T602X_SRAM_BASE +
                          (uint64_t)page * NTASI_AGX_UAT_PAGE_SIZE;
        status = AgxkmdUatKernelMapPages(Dev, nextDva, pages, sramPages,
                                         AgxkmdUatKernelFwSharedRwMmioVa);
        if (!NT_SUCCESS(status)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: SGX SRAM UAT map failed: 0x%08lx\n",
                       (ULONG)status);
            goto fail;
        }
        Dev->MmioMappings[recordIndex].InUse = TRUE;
        Dev->MmioMappings[recordIndex].Dva = nextDva;
        Dev->MmioMappings[recordIndex].PageCount = sramPages;
        recordIndex++;
        Dev->MmioMappingCount = recordIndex;
        rc = ntasi_agx_iomap_blob_write_sram_ptr(
            blob, NTASI_AGX_INITDATA_G14X_V13_5_HWDATA_B_SIZE, nextDva);
        if (rc != NTASI_AGX_IOMAP_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto fail;
        }
    }

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
               "AppleAgxGpu: io_mappings populated: %u UAT aliases, VA "
               "0x%llx..0x%llx, sgx_sram_ptr set\n",
               recordIndex,
               (unsigned long long)NTASI_AGX_IOMAP_IOVA_MMIO_START,
               (unsigned long long)(nextDva +
                                    NTASI_AGX_IOMAP_T602X_SRAM_SIZE));
    ExFreePoolWithTag(pages, AGXKMD_MMIO_PAGES_POOL_TAG);
    return STATUS_SUCCESS;

fail:
    /* Keep every record reachable; FirmwareBootFail runs
     * AgxkmdMmioMappingsRelease after the peer is proven stopped. */
    ExFreePoolWithTag(pages, AGXKMD_MMIO_PAGES_POOL_TAG);
    return status;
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
#if AGXKMD_DEBUG_HARD_FAULTS
    /* fault_control = 0 = HARD FAULTS (Asahi module param doc: "0x0: hard
     * faults, 0xb: macOS default"; m1n1's own AGX demo ships 0). The TA stall
     * is silent under 0xb; under 0 a masked fault becomes a named fault with
     * a fault address -- the single most informative bit available. Offset
     * 0x15820 computed from m1n1's python constructs for G14X/V13.5. */
    *(uint32_t *)((uint8_t *)Dev
                      ->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS]
                      .Backing.CpuAddress +
                  0x15820u) = 0;
#endif
#if AGXKMD_DEBUG_KTRACE_ENABLE
    /* DIAGNOSTIC: make the firmware talk. ktrace_enable is the FIRST u32 of
     * RegionC/globals (m1n1 initdata.py:1798, no version gate; Asahi keeps
     * `//ktrace_enable: 0xffffffff` commented at initdata.rs:716). The TA
     * stall is silent -- no fault, no event, no timeout -- and every address
     * and value the TA consumes has been verified, so the remaining witness
     * is the firmware's own trace. 0xffffffff enables all trace sources;
     * fwlog_ring2/KTRACE channel watermarks then move and the existing
     * fwlog dump + decoder can read them. */
    *(uint32_t *)Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS]
         .Backing.CpuAddress = 0xffffffffu;
#endif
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

    /* The copied HwDataB is now bit-identical to the (validated) preboot
     * blob, whose io_mappings and sgx_sram_ptr are zero. Fill them, or
     * refuse the boot: publishing the graph without them reproduces the
     * measured KickFW stall exactly. */
    status = AgxkmdInitdataIoMappingsPopulate(Dev);
    if (!NT_SUCCESS(status))
        goto fail;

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
    initdataStatus = AgxkmdMmioMappingsRelease(Dev);
    if (!NT_SUCCESS(initdataStatus)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: io_mappings recovery retained live "
                   "mappings: 0x%08lx\n", (ULONG)initdataStatus);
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
    status = AgxkmdMmioMappingsRelease(Dev);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware shutdown retained io_mappings "
                   "aliases: 0x%08lx\n", (ULONG)status);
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
