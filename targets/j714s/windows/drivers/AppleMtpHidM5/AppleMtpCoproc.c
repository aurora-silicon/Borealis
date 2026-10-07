/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* See AppleMtpCoproc.h. */

#include "AppleMtpCoproc.h"

#define MTP_COPROC_LOG(_level, _format, ...)                              \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                             \
               "AppleMtpHidM5/coproc: " _format, __VA_ARGS__))

/* ---- ASC MMIO transport ------------------------------------------------ */

static uint32_t
CoprocCpuRead32(
    void *Opaque,
    uint32_t Offset
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;

    return READ_REGISTER_ULONG((volatile ULONG *)(coproc->AscBase + Offset));
}

static void
CoprocCpuWrite32(
    void *Opaque,
    uint32_t Offset,
    uint32_t Value
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;

    WRITE_REGISTER_ULONG((volatile ULONG *)(coproc->AscBase + Offset), Value);
}

static uint32_t
CoprocMailboxRead32(
    void *Opaque,
    uint32_t Offset
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;

    return READ_REGISTER_ULONG((volatile ULONG *)(coproc->MboxBase + Offset));
}

static uint64_t
CoprocMailboxRead64(
    void *Opaque,
    uint32_t Offset
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;

    return READ_REGISTER_ULONG64(
        (volatile ULONG64 *)(coproc->MboxBase + Offset));
}

static void
CoprocMailboxWrite64(
    void *Opaque,
    uint32_t Offset,
    uint64_t Value
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;

    WRITE_REGISTER_ULONG64(
        (volatile ULONG64 *)(coproc->MboxBase + Offset), Value);
}

static void
CoprocBarrier(
    void *Opaque
    )
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void
CoprocService(
    void *Opaque
    )
{
    UNREFERENCED_PARAMETER(Opaque);
    /*
     * Bounded waits call this once per poll.  At PASSIVE_LEVEL yield the
     * CPU for about one clock tick; at DISPATCH_LEVEL (periodic servicing
     * after boot) only a short stall is permitted.
     */
    if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
        LARGE_INTEGER interval;

        interval.QuadPart = -10000; /* 1 ms in 100 ns units, relative */
        (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        KeStallExecutionProcessor(10);
    }
}

/* ---- RTKit shared memory ----------------------------------------------- */

static int
CoprocAllocateShared(
    void *Opaque,
    uint8_t Endpoint,
    size_t Size,
    struct ntasi_rtkit_shared_buffer *Buffer
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;
    PAPPLE_X1N1_DMA_BUFFER dma;
    NTSTATUS status;

    if (coproc->BufferCount >= APPLE_MTP_COPROC_BUFFER_COUNT)
        return -1;
    dma = &coproc->Buffers[coproc->BufferCount];
    status = AppleX1n1DmaAllocate(coproc->Dart, Size, dma);
    if (!NT_SUCCESS(status)) {
        MTP_COPROC_LOG(DPFLTR_ERROR_LEVEL,
                       "endpoint=%u shared buffer %Iu bytes failed %08lx (hvc op %lx result %llx)\n",
                       Endpoint, Size, status, coproc->Dart->LastHvcOp,
                       coproc->Dart->LastHvcResult);
        return -1;
    }
    coproc->BufferEndpoints[coproc->BufferCount] = Endpoint;
    coproc->BufferCount++;
    Buffer->cpu_address = dma->Va;
    Buffer->device_address = dma->Iova;
    Buffer->size = dma->Size;
    MTP_COPROC_LOG(DPFLTR_INFO_LEVEL,
                   "endpoint=%u shared buffer %Iu bytes pa=%llx iova=%llx\n",
                   Endpoint, dma->Size, (ULONGLONG)dma->Pa.QuadPart, dma->Iova);
    return 0;
}

static void
CoprocReleaseShared(
    void *Opaque,
    uint8_t Endpoint,
    struct ntasi_rtkit_shared_buffer *Buffer
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;
    ULONG index;

    UNREFERENCED_PARAMETER(Endpoint);
    for (index = 0; index < coproc->BufferCount; index++) {
        if (coproc->Buffers[index].Va == Buffer->cpu_address) {
            AppleX1n1DmaFree(coproc->Dart, &coproc->Buffers[index]);
            break;
        }
    }
    Buffer->cpu_address = NULL;
    Buffer->device_address = 0;
    Buffer->size = 0;
}

static int
CoprocMapFirmwareBuffer(
    void *Opaque,
    uint8_t Endpoint,
    uint64_t DeviceAddress,
    size_t Size,
    struct ntasi_rtkit_shared_buffer *Buffer
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;
    ULONGLONG start = (ULONGLONG)coproc->SramPa.QuadPart;
    ULONGLONG end = start + coproc->SramLength;

    UNREFERENCED_PARAMETER(Endpoint); /* only logged in checked builds */
    if (coproc->SramBase == NULL || coproc->SramLength == 0U ||
        DeviceAddress < start || DeviceAddress >= end ||
        Size > end - DeviceAddress) {
        MTP_COPROC_LOG(DPFLTR_ERROR_LEVEL,
                       "endpoint=%u firmware buffer %llx+%Iu outside SRAM window\n",
                       Endpoint, DeviceAddress, Size);
        return -1;
    }
    Buffer->cpu_address = coproc->SramBase + (DeviceAddress - start);
    Buffer->device_address = DeviceAddress;
    Buffer->size = Size;
    MTP_COPROC_LOG(DPFLTR_INFO_LEVEL,
                   "endpoint=%u firmware buffer %llx+%Iu mapped from SRAM\n",
                   Endpoint, DeviceAddress, Size);
    return 0;
}

static void
CoprocCrashed(
    void *Opaque,
    const struct ntasi_rtkit_shared_buffer *Crashlog
    )
{
    PAPPLE_MTP_COPROC coproc = Opaque;

    UNREFERENCED_PARAMETER(Crashlog);
    coproc->Crashed = TRUE;
    MTP_COPROC_LOG(DPFLTR_ERROR_LEVEL, "RTKit crash reported%s\n", "");
}

/* ---- public ------------------------------------------------------------ */

NTSTATUS
AppleMtpCoprocBoot(
    PAPPLE_MTP_COPROC Coproc
    )
{
    static const struct ntasi_asc_ops ascOps = {
        .cpu_read32 = CoprocCpuRead32,
        .cpu_write32 = CoprocCpuWrite32,
        .mailbox_read32 = CoprocMailboxRead32,
        .mailbox_read64 = CoprocMailboxRead64,
        .mailbox_write64 = CoprocMailboxWrite64,
        .dma_read_barrier = CoprocBarrier,
        .dma_write_barrier = CoprocBarrier,
        .service = CoprocService,
    };
    struct ntasi_rtkit_runtime_ops rtkitOps;
    int status;

    if (Coproc == NULL || Coproc->AscBase == NULL ||
        Coproc->MboxBase == NULL || Coproc->Dart == NULL ||
        !Coproc->Dart->Ready)
        return STATUS_INVALID_DEVICE_STATE;
    if (Coproc->Booted)
        return STATUS_SUCCESS;

    status = ntasi_asc_init(&Coproc->Asc, &ascOps, Coproc,
                            APPLE_MTP_COPROC_POLL_LIMIT);
    if (status != NTASI_ASC_OK)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(&rtkitOps, sizeof(rtkitOps));
    rtkitOps.allocate_shared = CoprocAllocateShared;
    rtkitOps.release_shared = CoprocReleaseShared;
    rtkitOps.crashed = CoprocCrashed;
    rtkitOps.map_firmware_buffer = CoprocMapFirmwareBuffer;
    status = ntasi_rtkit_runtime_init(&Coproc->Rtkit, &Coproc->Asc, &rtkitOps,
                                      Coproc, APPLE_MTP_COPROC_POLL_LIMIT);
    if (status != NTASI_RTKIT_RUNTIME_OK)
        return STATUS_INVALID_PARAMETER;

    /*
     * rtkit-helper: plain writel(CPU_CONTROL_RUN) then apple_rtkit_wake(),
     * which transmits SET_IOP_PWR_STATE(INIT).  That is the M1N1 boot shape
     * of the shared runtime with an exclusive (plain) run-bit write.
     */
    Coproc->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_M1N1;
    Coproc->Rtkit.cpu_start_exclusive = true;

    MTP_COPROC_LOG(DPFLTR_INFO_LEVEL,
                   "boot: cpu_control=%08lx cpu_status=%08lx\n",
                   CoprocCpuRead32(Coproc, NTASI_ASC_CPU_CONTROL),
                   CoprocCpuRead32(Coproc, NTASI_ASC_CPU_STATUS));
    status = ntasi_rtkit_runtime_boot(&Coproc->Rtkit);
    Coproc->LastStatus = status;
    MTP_COPROC_LOG(status == NTASI_RTKIT_RUNTIME_OK ?
                       DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                   "boot: status=%d step=%lu hello=%08lx endpoints=%08lx iop=%x ap=%x rx=%lu tx=%lu\n",
                   status, Coproc->Rtkit.boot_step, Coproc->Rtkit.hello_version,
                   Coproc->Rtkit.system_endpoints, Coproc->Rtkit.iop_power,
                   Coproc->Rtkit.ap_power, Coproc->Rtkit.messages_received,
                   Coproc->Rtkit.messages_sent);
    if (status != NTASI_RTKIT_RUNTIME_OK)
        return STATUS_DEVICE_NOT_READY;
    Coproc->Booted = TRUE;
    return STATUS_SUCCESS;
}

void
AppleMtpCoprocService(
    PAPPLE_MTP_COPROC Coproc
    )
{
    ULONG budget;

    if (Coproc == NULL || !Coproc->Booted || Coproc->Crashed)
        return;
    for (budget = 0; budget < 16U; budget++) {
        struct ntasi_asc_message message;
        int status = ntasi_rtkit_runtime_service(&Coproc->Rtkit, &message);

        if (status == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            return;
        if (status == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            /* MTP carries HID over DockChannel; no application endpoint
             * is started here, so this is logged and dropped. */
            Coproc->ApplicationMessages++;
            continue;
        }
        if (status < 0) {
            Coproc->ServiceErrors++;
            Coproc->LastStatus = status;
            if (status == NTASI_RTKIT_RUNTIME_ERR_CRASHED)
                Coproc->Crashed = TRUE;
            return;
        }
    }
}

void
AppleMtpCoprocShutdown(
    PAPPLE_MTP_COPROC Coproc
    )
{
    ULONG index;

    if (Coproc == NULL)
        return;
    if (Coproc->Booted && !Coproc->Crashed) {
        /* rtkit-helper remove: quiesce, then clear CPU_CONTROL. */
        int status = ntasi_rtkit_runtime_quiesce(&Coproc->Rtkit);

        MTP_COPROC_LOG(DPFLTR_INFO_LEVEL, "quiesce status=%d\n", status);
        if (status == NTASI_RTKIT_RUNTIME_OK)
            CoprocCpuWrite32(Coproc, NTASI_ASC_CPU_CONTROL, 0U);
    }
    Coproc->Booted = FALSE;
    ntasi_rtkit_runtime_release_buffers(&Coproc->Rtkit);
    for (index = 0; index < APPLE_MTP_COPROC_BUFFER_COUNT; index++)
        AppleX1n1DmaFree(Coproc->Dart, &Coproc->Buffers[index]);
    Coproc->BufferCount = 0;
}
