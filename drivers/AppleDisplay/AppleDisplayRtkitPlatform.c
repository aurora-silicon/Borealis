/* SPDX-License-Identifier: MIT */
#include "AppleDisplayRtkitPlatform.h"
#include "AppleDisplayDcpResourceCore.h"
#include "AppleDisplayModeCore.h"

#define APPLE_DISPLAY_RTKIT_POOL_TAG 'ktRD'

typedef struct _APPLE_DISPLAY_RTKIT_ALLOCATION {
    PVOID RawVa;
    SIZE_T RawSize;
    SIZE_T AlignedSize;
    uint64_t PhysicalPages[ANYSIZE_ARRAY];
} APPLE_DISPLAY_RTKIT_ALLOCATION, *PAPPLE_DISPLAY_RTKIT_ALLOCATION;

static BOOLEAN AppleDisplayRangeValid(SIZE_T Length, uint32_t Offset,
                                      SIZE_T Width)
{
    return Width <= Length && (SIZE_T)Offset <= Length - Width;
}

static uint32_t AppleDisplayAscCpuRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (!AppleDisplayRangeValid(Platform->CpuRegisterLength, Offset,
                                sizeof(ULONG))) {
        return 0;
    }
    return READ_REGISTER_ULONG(
        (volatile ULONG *)(Platform->CpuRegisters + Offset));
}

static void AppleDisplayAscCpuWrite32(void *Opaque, uint32_t Offset,
                                      uint32_t Value)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (AppleDisplayRangeValid(Platform->CpuRegisterLength, Offset,
                               sizeof(ULONG))) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Platform->CpuRegisters + Offset), Value);
    }
}

static uint32_t AppleDisplayAscMailboxRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (!AppleDisplayRangeValid(Platform->MailboxRegisterLength, Offset,
                                sizeof(ULONG))) {
        return NTASI_ASC_MBOX_CONTROL_EMPTY;
    }
    return READ_REGISTER_ULONG(
        (volatile ULONG *)(Platform->MailboxRegisters + Offset));
}

static uint64_t AppleDisplayAscMailboxRead64(void *Opaque, uint32_t Offset)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (!AppleDisplayRangeValid(Platform->MailboxRegisterLength, Offset,
                                sizeof(ULONG64))) {
        return 0;
    }
    return READ_REGISTER_ULONG64(
        (volatile ULONG64 *)(Platform->MailboxRegisters + Offset));
}

static void AppleDisplayAscMailboxWrite64(void *Opaque, uint32_t Offset,
                                          uint64_t Value)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (AppleDisplayRangeValid(Platform->MailboxRegisterLength, Offset,
                               sizeof(ULONG64))) {
        WRITE_REGISTER_ULONG64(
            (volatile ULONG64 *)(Platform->MailboxRegisters + Offset),
            Value);
    }
}

static void AppleDisplayAscReadBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void AppleDisplayAscWriteBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void AppleDisplayAscService(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(1);
}

static const struct ntasi_asc_ops AppleDisplayAscOps = {
    AppleDisplayAscCpuRead32,
    AppleDisplayAscCpuWrite32,
    AppleDisplayAscMailboxRead32,
    AppleDisplayAscMailboxRead64,
    AppleDisplayAscMailboxWrite64,
    AppleDisplayAscReadBarrier,
    AppleDisplayAscWriteBarrier,
    AppleDisplayAscService,
};

static uint64_t AppleDisplayRtkitHighestPhysical(
    const APPLE_DISPLAY_RTKIT_PLATFORM *Platform)
{
    return Platform->Dart->Snapshot.pa_width == 63u
               ? UINT64_MAX >> 1
               : (UINT64_C(1) << Platform->Dart->Snapshot.pa_width) - 1u;
}

static int AppleDisplayRtkitAllocatePages(
    void *Opaque, uint8_t Endpoint, size_t Size, size_t Alignment,
    struct asi_dcp_rtkit_page_allocation *Allocation)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_RTKIT_ALLOCATION Cookie;
    PHYSICAL_ADDRESS Lowest;
    PHYSICAL_ADDRESS Highest;
    PHYSICAL_ADDRESS Boundary;
    PHYSICAL_ADDRESS RawPhysical;
    SIZE_T RawSize;
    SIZE_T PageCount;
    SIZE_T CookieSize;
    SIZE_T Offset;
    SIZE_T Index;
    PVOID RawVa;
    uint64_t AlignedPhysical;
    uint64_t HighestPhysical;

    UNREFERENCED_PARAMETER(Endpoint);
    if (Platform == NULL || Allocation == NULL || Size == 0 ||
        Alignment != NTASI_DART_PAGE_SIZE ||
        (Size & (Alignment - 1u)) != 0 ||
        Size > SIZE_MAX - (Alignment - 1u)) {
        return -1;
    }
    PageCount = Size / Alignment;
    if (PageCount == 0 ||
        PageCount > (SIZE_MAX - FIELD_OFFSET(
                                  APPLE_DISPLAY_RTKIT_ALLOCATION,
                                  PhysicalPages)) /
                        sizeof(uint64_t)) {
        return -1;
    }
    CookieSize = FIELD_OFFSET(APPLE_DISPLAY_RTKIT_ALLOCATION,
                              PhysicalPages) +
                 PageCount * sizeof(uint64_t);
    Cookie = ExAllocatePool2(POOL_FLAG_NON_PAGED, CookieSize,
                             APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Cookie == NULL) {
        return -1;
    }
    RtlZeroMemory(Cookie, CookieSize);
    RawSize = Size + (Alignment - 1u);
    HighestPhysical = AppleDisplayRtkitHighestPhysical(Platform);
    Lowest.QuadPart = 0;
    Highest.QuadPart = (LONGLONG)HighestPhysical;
    Boundary.QuadPart = 0;
    RawVa = MmAllocateContiguousMemorySpecifyCache(
        RawSize, Lowest, Highest, Boundary, MmNonCached);
    if (RawVa == NULL) {
        ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return -1;
    }
    RawPhysical = MmGetPhysicalAddress(RawVa);
    if (RawPhysical.QuadPart < 0) {
        MmFreeContiguousMemory(RawVa);
        ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return -1;
    }
    Offset = (SIZE_T)((Alignment -
                       ((uint64_t)RawPhysical.QuadPart & (Alignment - 1u))) &
                      (Alignment - 1u));
    AlignedPhysical = (uint64_t)RawPhysical.QuadPart + Offset;
    if (AlignedPhysical > HighestPhysical ||
        Size - 1u > HighestPhysical - AlignedPhysical) {
        MmFreeContiguousMemory(RawVa);
        ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return -1;
    }
    Cookie->RawVa = RawVa;
    Cookie->RawSize = RawSize;
    Cookie->AlignedSize = Size;
    for (Index = 0; Index < PageCount; Index++) {
        Cookie->PhysicalPages[Index] =
            AlignedPhysical + (uint64_t)Index * Alignment;
    }
    Allocation->cpu_address = (uint8_t *)RawVa + Offset;
    Allocation->size = Size;
    Allocation->physical_pages = Cookie->PhysicalPages;
    Allocation->page_count = PageCount;
    Allocation->cookie = Cookie;
    RtlZeroMemory(Allocation->cpu_address, Size);
    return 0;
}

static void AppleDisplayRtkitReleasePages(
    void *Opaque, uint8_t Endpoint,
    struct asi_dcp_rtkit_page_allocation *Allocation)
{
    PAPPLE_DISPLAY_RTKIT_ALLOCATION Cookie;

    UNREFERENCED_PARAMETER(Opaque);
    UNREFERENCED_PARAMETER(Endpoint);
    if (Allocation == NULL || Allocation->cookie == NULL) {
        return;
    }
    Cookie = Allocation->cookie;
    MmFreeContiguousMemory(Cookie->RawVa);
    ExFreePoolWithTag(Cookie, APPLE_DISPLAY_RTKIT_POOL_TAG);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static void AppleDisplayRtkitCrashed(
    void *Opaque, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    UNREFERENCED_PARAMETER(Crashlog);
    InterlockedExchange(&Platform->Crashed, 1);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
               "AppleDisplay: DCP RTKit crash notification\n");
}

static const struct asi_dcp_rtkit_transport_ops AppleDisplayRtkitOps = {
    AppleDisplayRtkitAllocatePages,
    AppleDisplayRtkitReleasePages,
    AppleDisplayRtkitCrashed,
};

BOOLEAN AppleDisplayRtkitPlatformIsrPeek(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    ULONG Control;

    if (Platform == NULL || Platform->MailboxRegisters == NULL) {
        return FALSE;
    }
    Control = READ_REGISTER_ULONG(
        (PULONG)(Platform->MailboxRegisters + NTASI_ASC_MBOX_I2A_CONTROL));
    return (Control & NTASI_ASC_MBOX_CONTROL_EMPTY) == 0 ? TRUE : FALSE;
}

VOID AppleDisplayRtkitPlatformIsrReceive(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _Out_ uint64_t *Payload, _Out_ uint32_t *Endpoint)
{
    if (Payload != NULL) {
        *Payload = 0;
    }
    if (Endpoint != NULL) {
        *Endpoint = 0;
    }
    if (Platform == NULL || Platform->MailboxRegisters == NULL ||
        Payload == NULL || Endpoint == NULL) {
        return;
    }
    /*
     * Order matters and is hardware behaviour, not style: reading RECV1 is
     * what pops the entry and lets the FIFO -- and therefore the level
     * triggered line -- advance. RECV0 must be read first or the payload
     * belongs to the next message.
     */
    *Payload = READ_REGISTER_ULONG64(
        (PULONG64)(Platform->MailboxRegisters + NTASI_ASC_MBOX_I2A_RECV0));
    *Endpoint = (uint32_t)READ_REGISTER_ULONG64(
        (PULONG64)(Platform->MailboxRegisters + NTASI_ASC_MBOX_I2A_RECV1));
}

BOOLEAN AppleDisplayRtkitPlatformHasCrashed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    if (Platform == NULL) {
        return FALSE;
    }
    return InterlockedCompareExchange(&Platform->Crashed, 0, 0) != 0
               ? TRUE
               : FALSE;
}

static int AppleDisplayAfkAllocatePages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_afk_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;
    int Status;

    RtlZeroMemory(&RtkitAllocation, sizeof(RtkitAllocation));
    Status = AppleDisplayRtkitAllocatePages(
        Opaque, ASI_DCP_IB_ENDPOINT, Size, Alignment, &RtkitAllocation);
    if (Status != 0) {
        return Status;
    }
    Allocation->cpu_address = RtkitAllocation.cpu_address;
    Allocation->size = RtkitAllocation.size;
    Allocation->physical_pages = RtkitAllocation.physical_pages;
    Allocation->page_count = RtkitAllocation.page_count;
    Allocation->cookie = RtkitAllocation.cookie;
    return 0;
}

static void AppleDisplayAfkReleasePages(
    void *Opaque, struct asi_dcp_afk_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;

    RtkitAllocation.cpu_address = Allocation->cpu_address;
    RtkitAllocation.size = Allocation->size;
    RtkitAllocation.physical_pages = Allocation->physical_pages;
    RtkitAllocation.page_count = Allocation->page_count;
    RtkitAllocation.cookie = Allocation->cookie;
    AppleDisplayRtkitReleasePages(Opaque, ASI_DCP_IB_ENDPOINT,
                                  &RtkitAllocation);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static int AppleDisplayAfkSend(void *Opaque, uint8_t Endpoint,
                               uint64_t Payload)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    struct ntasi_asc_message Message;

    Message.payload = Payload;
    Message.endpoint = Endpoint;
    return ntasi_asc_send(&Platform->Asc, &Message) == NTASI_ASC_OK ? 0 : -1;
}

static void AppleDisplayAfkReadBarrier(void *Opaque)
{
    AppleDisplayAscReadBarrier(Opaque);
}

static void AppleDisplayAfkWriteBarrier(void *Opaque)
{
    AppleDisplayAscWriteBarrier(Opaque);
}

static const struct asi_dcp_afk_transport_ops AppleDisplayAfkOps = {
    AppleDisplayAfkAllocatePages,
    AppleDisplayAfkReleasePages,
    AppleDisplayAfkSend,
    AppleDisplayAfkReadBarrier,
    AppleDisplayAfkWriteBarrier,
};

static int AppleDisplayIbootAllocatePages(
    void *Opaque, size_t Size, size_t Alignment,
    struct asi_dcp_iboot_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;
    int Status;

    RtlZeroMemory(&RtkitAllocation, sizeof(RtkitAllocation));
    Status = AppleDisplayRtkitAllocatePages(
        Opaque, ASI_DCP_IB_ENDPOINT, Size, Alignment, &RtkitAllocation);
    if (Status != 0) {
        return Status;
    }
    Allocation->cpu_address = RtkitAllocation.cpu_address;
    Allocation->size = RtkitAllocation.size;
    Allocation->physical_pages = RtkitAllocation.physical_pages;
    Allocation->page_count = RtkitAllocation.page_count;
    Allocation->cookie = RtkitAllocation.cookie;
    return 0;
}

static void AppleDisplayIbootReleasePages(
    void *Opaque, struct asi_dcp_iboot_page_allocation *Allocation)
{
    struct asi_dcp_rtkit_page_allocation RtkitAllocation;

    RtkitAllocation.cpu_address = Allocation->cpu_address;
    RtkitAllocation.size = Allocation->size;
    RtkitAllocation.physical_pages = Allocation->physical_pages;
    RtkitAllocation.page_count = Allocation->page_count;
    RtkitAllocation.cookie = Allocation->cookie;
    AppleDisplayRtkitReleasePages(Opaque, ASI_DCP_IB_ENDPOINT,
                                  &RtkitAllocation);
    RtlZeroMemory(Allocation, sizeof(*Allocation));
}

static int AppleDisplayPumpOne(void *Opaque)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    struct ntasi_asc_message Message;
    int Status;

    Status = asi_dcp_rtkit_transport_service(&Platform->Transport,
                                                &Message);
    if (Status == NTASI_RTKIT_RUNTIME_NO_MESSAGE ||
        Status == NTASI_RTKIT_RUNTIME_OK) {
        return 0;
    }
    if (Status != NTASI_RTKIT_RUNTIME_APP_MESSAGE ||
        Message.endpoint != ASI_DCP_IB_ENDPOINT ||
        asi_dcp_afk_transport_handle(&Platform->IbootAfk,
                                       Message.payload) < 0) {
        return -1;
    }
    return 0;
}

static const struct asi_dcp_iboot_runtime_ops AppleDisplayIbootOps = {
    AppleDisplayIbootAllocatePages,
    AppleDisplayIbootReleasePages,
    AppleDisplayPumpOne,
    AppleDisplayAfkReadBarrier,
    AppleDisplayAfkWriteBarrier,
};

static int AppleDisplayDcpepPump(void *Opaque)
{
    LARGE_INTEGER Delay;

    UNREFERENCED_PARAMETER(Opaque);
    Delay.QuadPart = -(LONGLONG)ASI_DCP_DCPEP_WAIT_INTERVAL_US * 10;
    return NT_SUCCESS(KeDelayExecutionThread(KernelMode, FALSE, &Delay))
               ? 0
               : -1;
}

static uint64_t AppleDisplayDcpepNowUs(void *Opaque)
{
    ULONG64 Qpc = 0;

    UNREFERENCED_PARAMETER(Opaque);
    return (uint64_t)KeQueryInterruptTimePrecise(&Qpc) / 10u;
}

static int AppleDisplayDcpepOtherApplication(
    void *Opaque, const struct ntasi_asc_message *Message)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (Platform == NULL || Message == NULL ||
        Message->endpoint != ASI_DCP_IB_ENDPOINT ||
        !Platform->IbootAfkInitialized) {
        return -1;
    }
    return asi_dcp_afk_transport_handle(&Platform->IbootAfk,
                                          Message->payload) < 0
               ? -1
               : 0;
}

/*
 * A monotonic nanosecond clock for swap accounting. Interrupt time is used
 * rather than system time because it does not step with clock adjustments,
 * and the swap tracker's phase model would read a step as a discontinuity.
 */
static uint64_t AppleDisplayNowNs(void)
{
    ULONG64 Qpc = 0;

    return (uint64_t)KeQueryInterruptTimePrecise(&Qpc) * 100u;
}

#define APPLE_DISPLAY_POLLING_SWAP_DEADLINE_FRAMES 8u

static NTSTATUS AppleDisplayDcpepRuntimeStatus(int CoreStatus);

/*
 * Shipping J414s firmware currently has no published DCP interrupt
 * resources, so D589 can arrive after A408's synchronous ACK with nobody to
 * drain endpoint 0x37.  Wait here, on the existing PASSIVE display worker and
 * under its DcpRuntimeLock serialization, until this exact swap is terminal.
 * Eight frames is long enough to cover normal presentation jitter while
 * remaining far below dxgkrnl's watchdog.  A missing completion becomes an
 * explicit uncertain transaction instead of silently occupying the one
 * outstanding-present slot forever.
 */
static NTSTATUS AppleDisplayAwaitPollingSwap(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t SwapId)
{
    enum asi_disp_swap_outcome Outcome;
    enum asi_disp_swap_abandon_reason Reason;
    uint64_t DeadlineNs;
    uint64_t StartNs;
    uint64_t NowNs;
    int CoreStatus;

    if (Platform == NULL || SwapId == 0 ||
        Platform->Swap.frame_period_ns == 0 ||
        Platform->Swap.frame_period_ns >
            UINT64_MAX / APPLE_DISPLAY_POLLING_SWAP_DEADLINE_FRAMES) {
        return STATUS_INVALID_PARAMETER;
    }
    DeadlineNs = Platform->Swap.frame_period_ns *
                 APPLE_DISPLAY_POLLING_SWAP_DEADLINE_FRAMES;
    StartNs = AppleDisplayNowNs();
    for (;;) {
        if (asi_disp_swap_outcome(&Platform->Swap, SwapId, &Outcome,
                                  &Reason) != ASI_DISP_SWAP_OK) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (Outcome == ASI_DISP_SWAP_OUTCOME_COMPLETED)
            return STATUS_SUCCESS;
        if (Outcome == ASI_DISP_SWAP_OUTCOME_ABANDONED)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        if (Outcome == ASI_DISP_SWAP_OUTCOME_UNCERTAIN)
            return STATUS_IO_TIMEOUT;

        CoreStatus = asi_dcp_dcpep_runtime_poll(&Platform->Dcpep);
        if (CoreStatus < 0)
            return AppleDisplayDcpepRuntimeStatus(CoreStatus);

        if (asi_disp_swap_outcome(&Platform->Swap, SwapId, &Outcome,
                                  &Reason) != ASI_DISP_SWAP_OK) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (Outcome == ASI_DISP_SWAP_OUTCOME_COMPLETED)
            return STATUS_SUCCESS;
        if (Outcome == ASI_DISP_SWAP_OUTCOME_ABANDONED)
            return STATUS_DEVICE_PROTOCOL_ERROR;

        NowNs = AppleDisplayNowNs();
        if (NowNs < StartNs || NowNs - StartNs >= DeadlineNs) {
            (void)asi_disp_swap_expire(&Platform->Swap, NowNs, DeadlineNs);
            return STATUS_IO_TIMEOUT;
        }
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE &&
            AppleDisplayDcpepPump(Platform) != 0) {
            return STATUS_IO_DEVICE_ERROR;
        }
    }
}

/*
 * The present-completion path. DCP raises these callbacks on endpoint 0x37
 * while the AP's own call is still outstanding, so this runs on the thread
 * inside asi_dcp_dcpep_runtime_call -- reentrancy the GPU interface contract
 * names explicitly.
 *
 * Returning non-zero declines a callback; the runtime acknowledges it anyway
 * with a zeroed reply so DCP is never left waiting on this driver.
 */
static int AppleDisplayDcpepCallback(void *Opaque, const char Tag[4],
                                     const uint8_t *Input,
                                     uint32_t InputLength, uint8_t *Output,
                                     uint32_t OutputLength)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    struct asi_dcpep_swap_complete Complete;
    struct asi_disp_swap_event Event;
    uint32_t SwapId;
    int SwapStatus;

    /* Neither callback returns a value; both are `Callback(void, ...)`
     * (m1n1 ipc.py:860, :863), so the reply region stays as the runtime
     * zeroed it. */
    UNREFERENCED_PARAMETER(Output);
    UNREFERENCED_PARAMETER(OutputLength);

    if (Platform == NULL || Tag == NULL || Input == NULL) {
        return -1;
    }
    if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, 4) == 4) {
        if (asi_dcpep_swap_complete_parse(Input, InputLength, &Complete) !=
            ASI_DCPEP_OK) {
            return -1;
        }
        /* Record what the wire actually carried before acting on it: this is
         * the evidence that settles the layout conflict. */
        Platform->SwapCompleteInputSize = Complete.input_size;
        Platform->SwapCompleteLayout = Complete.layout;
        SwapStatus = asi_disp_swap_completed_event(
            &Platform->Swap, Complete.swap_id, AppleDisplayNowNs(), &Event);
        if (SwapStatus == ASI_DISP_SWAP_OK &&
            Platform->SwapEventCallback != NULL) {
            Platform->SwapEventCallback(Platform->SwapEventContext, &Event);
        }
        return 0;
    }
    if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_ABORT_TAG, 4) == 4) {
        if (asi_dcpep_swap_abort_parse(Input, InputLength, &SwapId) !=
            ASI_DCPEP_OK) {
            return -1;
        }
        SwapStatus = asi_disp_swap_abandoned_event(
            &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_ABORTED, &Event);
        if (SwapStatus == ASI_DISP_SWAP_OK &&
            Platform->SwapEventCallback != NULL) {
            Platform->SwapEventCallback(Platform->SwapEventContext, &Event);
        }
        return 0;
    }
    return -1;
}

static const struct asi_dcp_dcpep_runtime_ops AppleDisplayDcpepOps = {
    AppleDisplayDcpepPump,
    AppleDisplayDcpepOtherApplication,
    AppleDisplayDcpepCallback,
    AppleDisplayDcpepNowUs,
};

static NTSTATUS AppleDisplayDcpepRuntimeStatus(int CoreStatus)
{
    switch (CoreStatus) {
    case ASI_DCP_DCPEP_RUNTIME_OK:
        return STATUS_SUCCESS;
    case ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case ASI_DCP_DCPEP_RUNTIME_ERR_TRANSPORT:
        return STATUS_IO_DEVICE_ERROR;
    case ASI_DCP_DCPEP_RUNTIME_ERR_PROTOCOL:
    case ASI_DCP_DCPEP_RUNTIME_ERR_RANGE:
    case ASI_DCP_DCPEP_RUNTIME_ERR_FIRMWARE:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    case ASI_DCP_DCPEP_RUNTIME_ERR_ARGUMENT:
    case ASI_DCP_DCPEP_RUNTIME_ERR_STATE:
    default:
        return STATUS_INVALID_DEVICE_STATE;
    }
}

static NTSTATUS AppleDisplayDcpepSwapStart(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t *OutSwapId)
{
    uint8_t Request[ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE];
    uint8_t Response[ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE];
    uint32_t Ret;
    int CoreStatus;

    uint32_t SwapId;

    if (OutSwapId == NULL ||
        asi_dcpep_swap_start_v13_5_pack(0, Request) != ASI_DCPEP_OK) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    CoreStatus = asi_dcp_dcpep_runtime_call(
        &Platform->Dcpep, "A407", Request, sizeof(Request), sizeof(Response),
        Response, sizeof(Response));
    if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK ||
        asi_dcpep_swap_start_v13_5_response_parse(
            Response, sizeof(Response), &SwapId, &Ret) !=
            ASI_DCPEP_OK ||
        Ret != 0) {
        return CoreStatus == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT
                   ? STATUS_IO_TIMEOUT
                   : STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Platform->SwapId = SwapId;
    *OutSwapId = SwapId;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayPumpAfk(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    enum ntasi_afk_runtime_state Target)
{
    ULONG Attempt;

    for (Attempt = 0; Attempt < APPLE_DISPLAY_RTKIT_POLL_LIMIT; Attempt++) {
        if (Platform->IbootAfk.afk.state == Target) {
            return STATUS_SUCCESS;
        }
        if (AppleDisplayPumpOne(Platform) != 0) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
    }
    return STATUS_IO_TIMEOUT;
}

NTSTATUS AppleDisplayRtkitPlatformPrepare(
    _Out_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR RegisterBase,
    _In_ SIZE_T RegisterLength,
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Dart)
{
    int CoreStatus;

    if (Platform == NULL || RegisterBase == NULL || Dart == NULL ||
        !Dart->Attached ||
        ASI_DISP_DCP_ASC_CPU_OFFSET + ASI_DISP_DCP_ASC_CPU_LENGTH >
            RegisterLength ||
        ASI_DISP_DCP_MAILBOX_OFFSET + ASI_DISP_DCP_MAILBOX_LENGTH >
            RegisterLength) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Platform, sizeof(*Platform));
    if (asi_disp_swap_tracker_init(&Platform->Swap,
                                     ASI_DISP_SWAP_FRAME_NS_60HZ) !=
        ASI_DISP_SWAP_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Platform->CpuRegisters = RegisterBase + ASI_DISP_DCP_ASC_CPU_OFFSET;
    Platform->CpuRegisterLength = ASI_DISP_DCP_ASC_CPU_LENGTH;
    Platform->MailboxRegisters =
        RegisterBase + ASI_DISP_DCP_MAILBOX_OFFSET;
    Platform->MailboxRegisterLength = ASI_DISP_DCP_MAILBOX_LENGTH;
    Platform->Dart = Dart;
    Platform->BrightnessDac = ASI_DCPEP_BACKLIGHT_DEFAULT_DAC;
    Platform->BrightnessUpdatePending = FALSE;
    Platform->DcpepInitStatus = STATUS_NOT_SUPPORTED;
    CoreStatus = ntasi_asc_init(&Platform->Asc, &AppleDisplayAscOps, Platform,
                                APPLE_DISPLAY_ASC_POLL_LIMIT);
    if (CoreStatus != NTASI_ASC_OK) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    CoreStatus = asi_dcp_rtkit_transport_init(
        &Platform->Transport, &Dart->Runtime, &Platform->Asc,
        &AppleDisplayRtkitOps, Platform, APPLE_DISPLAY_RTKIT_POLL_LIMIT);
    if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    CoreStatus = asi_dcp_afk_transport_init(
        &Platform->IbootAfk, &Dart->Runtime, ASI_DCP_IB_ENDPOINT,
        &AppleDisplayAfkOps, Platform);
    if (CoreStatus != ASI_DCP_AFK_TRANSPORT_OK) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Platform->IbootAfkInitialized = TRUE;
    CoreStatus = asi_dcp_iboot_runtime_init(
        &Platform->Iboot, &Platform->IbootAfk, &Dart->Runtime,
        &AppleDisplayIbootOps, Platform, APPLE_DISPLAY_RTKIT_POLL_LIMIT);
    if (CoreStatus != ASI_DCP_IBOOT_RUNTIME_OK) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Platform->IbootInitialized = TRUE;
    Platform->CpuWasRunning = ntasi_asc_cpu_running(&Platform->Asc);
    Platform->Initialized = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformConfigureSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height)
{
    uint64_t MinimumStride;

    if (Platform == NULL || !Platform->Initialized || Platform->Booted ||
        DeviceAddress == 0 ||
        (DeviceAddress & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        Width == 0 || Height == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    MinimumStride = (uint64_t)Width * 4u;
    if (MinimumStride > UINT32_MAX || Stride != (uint32_t)MinimumStride) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    Platform->SurfaceDva = DeviceAddress;
    Platform->SurfaceStride = Stride;
    Platform->SurfaceWidth = Width;
    Platform->SurfaceHeight = Height;
    Platform->CurrentSurfaceToken = 0;
    Platform->CurrentSurfaceDva = DeviceAddress;
    Platform->CurrentSurfaceStride = Stride;
    Platform->CurrentSurfaceWidth = Width;
    Platform->CurrentSurfaceHeight = Height;
    Platform->SurfaceConfigured = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayIbootCommandNoPayload(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t Op,
    const uint8_t *Request, size_t RequestSize)
{
    int CoreStatus;

    CoreStatus = asi_dcp_iboot_runtime_command_no_response(
        &Platform->Iboot, Op, Request, RequestSize);
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT) {
        return STATUS_IO_TIMEOUT;
    }
    return CoreStatus == ASI_DCP_IBOOT_RUNTIME_OK
               ? STATUS_SUCCESS
               : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS AppleDisplayIbootCommand(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t Op,
    const uint8_t *Request, size_t RequestSize, uint8_t *Response,
    size_t ResponseCapacity, size_t *ResponseSize)
{
    int CoreStatus;

    CoreStatus = asi_dcp_iboot_runtime_command(
        &Platform->Iboot, Op, Request, RequestSize, Response,
        ResponseCapacity, ResponseSize);
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_OK) {
        return STATUS_SUCCESS;
    }
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT) {
        return STATUS_IO_TIMEOUT;
    }
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_STATE) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    return STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS AppleDisplayIbootSetPower(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, BOOLEAN Power)
{
    uint8_t Request[ASI_DCP_IB_SET_POWER_MSG_SIZE];

    (void)asi_dcp_ib_set_power_pack(Power != FALSE, Request);
    return AppleDisplayIbootCommandNoPayload(
        Platform, ASI_DCP_IB_OP_SET_POWER, Request, sizeof(Request));
}

static NTSTATUS AppleDisplayIbootSetSurface(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t DeviceAddress,
    uint32_t Stride, uint32_t Width, uint32_t Height)
{
    uint8_t Request[ASI_DCP_IB_SET_SURFACE_MSG_SIZE];

    (void)asi_dcp_ib_set_surface_pack(
        DeviceAddress, Stride, ASI_DCP_ADDR_PLANAR, Width,
        Height, ASI_DCP_FMT_BGRA, 2u,
        ASI_DCP_EOTF_GAMMA_SDR, ASI_DCP_XFRM_NONE, Request);
    return AppleDisplayIbootCommandNoPayload(
        Platform, ASI_DCP_IB_OP_SET_SURFACE, Request, sizeof(Request));
}

/*
 * AppleDisplay's public callbacks enter at PASSIVE_LEVEL, then serialize the
 * DCP runtime through DcpRuntimeLock.  ExAcquireFastMutex raises the caller to
 * APC_LEVEL while that lock is owned.  Helpers used on both sides of that
 * boundary must therefore accept PASSIVE_LEVEL and APC_LEVEL, but never a DPC
 * or interrupt caller: the transport may synchronously poll and wait.
 */
static BOOLEAN AppleDisplayRtkitPlatformIrqlTooHigh(VOID)
{
    return KeGetCurrentIrql() > APC_LEVEL;
}

static NTSTATUS AppleDisplayRtkitPlatformValidateSurface(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t DeviceAddress,
    uint32_t Stride, uint32_t Width, uint32_t Height)
{
    uint64_t MinimumStride;

    if (Platform == NULL || !Platform->Initialized || !Platform->Booted ||
        !Platform->IbootReady || !Platform->PanelPowered ||
        AppleDisplayRtkitPlatformIrqlTooHigh() || DeviceAddress == 0 ||
        (DeviceAddress & (NTASI_DART_PAGE_SIZE - 1u)) != 0 ||
        Width == 0 || Height == 0 ||
        Width != Platform->SurfaceWidth ||
        Height != Platform->SurfaceHeight) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(Platform)) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    MinimumStride = (uint64_t)Width * 4u;
    if (MinimumStride > UINT32_MAX || Stride != (uint32_t)MinimumStride ||
        Stride != Platform->SurfaceStride) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    return STATUS_SUCCESS;
}

static VOID AppleDisplayRtkitPlatformNotifySwap(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const struct asi_disp_swap_event *Event)
{
    if (Platform->SwapEventCallback != NULL)
        Platform->SwapEventCallback(Platform->SwapEventContext, Event);
}

static BOOLEAN AppleDisplayRtkitPlatformSwapCompleted(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t SwapId)
{
    enum asi_disp_swap_outcome Outcome;

    return asi_disp_swap_outcome(&Platform->Swap, SwapId, &Outcome, NULL) ==
               ASI_DISP_SWAP_OK &&
           Outcome == ASI_DISP_SWAP_OUTCOME_COMPLETED;
}

static VOID AppleDisplayRtkitPlatformAcceptSurface(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t SurfaceToken,
    uint64_t DeviceAddress, uint32_t Stride, uint32_t Width,
    uint32_t Height)
{
    Platform->CurrentSurfaceToken = SurfaceToken;
    Platform->CurrentSurfaceDva = DeviceAddress;
    Platform->CurrentSurfaceStride = Stride;
    Platform->CurrentSurfaceWidth = Width;
    Platform->CurrentSurfaceHeight = Height;
    Platform->BrightnessUpdatePending = FALSE;
}

static int AppleDisplayRtkitPlatformBuildSwapSubmit(
    void *Opaque, uint8_t *Input, uint32_t InputLength)
{
    const struct asi_dcpep_swap_submit_v13_5 *config =
        (const struct asi_dcpep_swap_submit_v13_5 *)Opaque;

    if (config == NULL || Input == NULL ||
        InputLength != ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE) {
        return ASI_DCPEP_ERR_ARGUMENT;
    }
    return asi_dcpep_swap_submit_v13_5_pack(config, Input);
}

static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint64_t DeviceAddress,
    uint32_t Stride, uint32_t Width, uint32_t Height,
    uint64_t SurfaceToken, BOOLEAN TrackTransaction, uint32_t *OutSwapId)
{
    NTSTATUS Status;
    uint32_t SwapId;
    int SwapStatus;

    if (OutSwapId == NULL)
        return STATUS_INVALID_PARAMETER;
    *OutSwapId = 0;
    Status = AppleDisplayRtkitPlatformValidateSurface(
        Platform, DeviceAddress, Stride, Width, Height);
    if (!NT_SUCCESS(Status))
        return Status;
    if (asi_disp_swap_presents_closed(&Platform->Swap))
        return STATUS_DEVICE_BUSY;

    if (Platform->DcpepReady) {
        uint8_t Response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE];
        struct asi_dcpep_swap_submit_v13_5 Config;
        struct asi_disp_swap_event Event;
        uint8_t OutBool;
        uint32_t EffectiveRefreshHz;
        uint32_t OpaqueOut;
        uint32_t Ret;
        int CoreStatus;

        if (asi_disp_j414s_refresh_from_selected_fps(
                Platform->SelectedTimingFps16_16,
                &EffectiveRefreshHz) != ASI_DISP_OK) {
            return STATUS_GRAPHICS_INVALID_FREQUENCY;
        }
        /* A407 is per present.  Reusing the boot-time id makes a late verdict
         * indistinguishable from a new transaction. */
        Status = AppleDisplayDcpepSwapStart(Platform, &SwapId);
        if (!NT_SUCCESS(Status))
            return Status;
        RtlZeroMemory(&Config, sizeof(Config));
        Config.swap_id = SwapId;
        Config.surface_id = 3u;
        Config.surface_iova = DeviceAddress;
        Config.width = Width;
        Config.height = Height;
        Config.stride = Stride;
        Config.use_timestamps = asi_dcpep_j414s_uses_timestamps(
            Width, Height, EffectiveRefreshHz);
        Config.timestamp = Config.use_timestamps
                               ? (uint64_t)EffectiveRefreshHz
                               : 0u;
        Config.use_backlight = true;
        Config.backlight_dac = Platform->BrightnessDac;
        Config.backlight_power = ASI_DCPEP_BACKLIGHT_POWER_ON;
        if (asi_dcpep_swap_submit_v13_5_validate(&Config) !=
            ASI_DCPEP_OK) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        }
        SwapStatus = asi_disp_swap_reserve(
            &Platform->Swap, SwapId, SurfaceToken, AppleDisplayNowNs());
        if (SwapStatus != ASI_DISP_SWAP_OK)
            return SwapStatus == ASI_DISP_SWAP_ERR_FULL
                       ? STATUS_INSUFFICIENT_RESOURCES
                       : STATUS_DEVICE_BUSY;
        /* This store is deliberately before A408.  The runtime may dispatch
         * D589 reentrantly from the call below. */
        *OutSwapId = SwapId;
        CoreStatus = asi_dcp_dcpep_runtime_call_build(
            &Platform->Dcpep, "A408",
            ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE, sizeof(Response),
            Response, sizeof(Response),
            AppleDisplayRtkitPlatformBuildSwapSubmit, &Config);
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT) {
            SwapStatus = asi_disp_swap_uncertain(
                &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_DEADLINE);
            if (SwapStatus == ASI_DISP_SWAP_ERR_STATE &&
                AppleDisplayRtkitPlatformSwapCompleted(Platform, SwapId)) {
                AppleDisplayRtkitPlatformAcceptSurface(
                    Platform, SurfaceToken, DeviceAddress, Stride, Width,
                    Height);
                return STATUS_SUCCESS;
            }
            return STATUS_IO_TIMEOUT;
        }
        if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK) {
            SwapStatus = asi_disp_swap_uncertain(
                &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_DEADLINE);
            if (SwapStatus == ASI_DISP_SWAP_ERR_STATE &&
                AppleDisplayRtkitPlatformSwapCompleted(Platform, SwapId)) {
                AppleDisplayRtkitPlatformAcceptSurface(
                    Platform, SurfaceToken, DeviceAddress, Stride, Width,
                    Height);
                return STATUS_SUCCESS;
            }
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (asi_dcpep_swap_submit_v13_5_response_parse(
                Response, sizeof(Response), &OutBool, &OpaqueOut, &Ret) !=
            ASI_DCPEP_OK) {
            SwapStatus = asi_disp_swap_uncertain(
                &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_DEADLINE);
            if (SwapStatus == ASI_DISP_SWAP_ERR_STATE &&
                AppleDisplayRtkitPlatformSwapCompleted(Platform, SwapId)) {
                AppleDisplayRtkitPlatformAcceptSurface(
                    Platform, SurfaceToken, DeviceAddress, Stride, Width,
                    Height);
                return STATUS_SUCCESS;
            }
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        UNREFERENCED_PARAMETER(OutBool);
        UNREFERENCED_PARAMETER(OpaqueOut);
        if (Ret != 0) {
            /* Asahi: a non-zero A408 return means "we'll never get a swap
             * complete event" (iomfb_template.c:1133-1143). Reaching a
             * terminal state here is what stops a present waiting forever. */
            SwapStatus = asi_disp_swap_abandoned_event(
                &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_REJECTED,
                &Event);
            if (SwapStatus == ASI_DISP_SWAP_OK)
                AppleDisplayRtkitPlatformNotifySwap(Platform, &Event);
            /* If D589 for this exact swap arrived inside A408, it is the
             * physical verdict and the contradictory response cannot undo it. */
            if (SwapStatus == ASI_DISP_SWAP_ERR_STATE) {
                if (AppleDisplayRtkitPlatformSwapCompleted(Platform,
                                                           SwapId)) {
                    AppleDisplayRtkitPlatformAcceptSurface(
                        Platform, SurfaceToken, DeviceAddress, Stride, Width,
                        Height);
                    return STATUS_SUCCESS;
                }
            }
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (asi_disp_swap_accept(&Platform->Swap, SwapId) !=
            ASI_DISP_SWAP_OK) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        AppleDisplayRtkitPlatformAcceptSurface(
            Platform, SurfaceToken, DeviceAddress, Stride, Width, Height);
        return AppleDisplayAwaitPollingSwap(Platform, SwapId);
    }

    /* Preserve v2's iboot behavior: it has no completion contract and may
     * republish its single quiesce-owned buffer indefinitely. */
    SwapId = ++Platform->SwapId;
    if (!TrackTransaction) {
        *OutSwapId = SwapId;
        return AppleDisplayIbootSetSurface(
            Platform, DeviceAddress, Stride, Width, Height);
    }
    /* The v3 iboot fallback has no D589. It still receives a local
     * correlation id, but retirement remains quiesce-only as advertised. */
    SwapStatus = asi_disp_swap_reserve(
        &Platform->Swap, SwapId, SurfaceToken, AppleDisplayNowNs());
    if (SwapStatus != ASI_DISP_SWAP_OK)
        return STATUS_DEVICE_BUSY;
    *OutSwapId = SwapId;
    Status = AppleDisplayIbootSetSurface(
        Platform, DeviceAddress, Stride, Width, Height);
    if (!NT_SUCCESS(Status)) {
        (void)asi_disp_swap_uncertain(
            &Platform->Swap, SwapId, ASI_DISP_SWAP_ABANDON_DEADLINE);
        return Status;
    }
    return asi_disp_swap_accept(&Platform->Swap, SwapId) ==
                   ASI_DISP_SWAP_OK
               ? STATUS_SUCCESS
               : STATUS_DEVICE_PROTOCOL_ERROR;
}

NTSTATUS AppleDisplayRtkitPlatformPublishSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height)
{
    uint32_t SwapId;

    /* v2 retains its quiesce-only ownership model in AppleDisplayScanoutState;
     * do not consume exact-retirement surface slots or expose its D589 to a
     * v3 client. */
    return AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, DeviceAddress, Stride, Width, Height, 0,
        Platform->DcpepReady, &SwapId);
}

NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceV3(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint64_t SurfaceToken, _Out_ uint32_t *OutSwapId)
{
    return AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, DeviceAddress, Stride, Width, Height, SurfaceToken,
        TRUE, OutSwapId);
}

NTSTATUS AppleDisplayRtkitPlatformApplyBrightness(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint32_t BrightnessDac)
{
    uint32_t SwapId;

    if (Platform == NULL || !Platform->Initialized || !Platform->Booted ||
        !Platform->IbootReady || !Platform->DcpepReady ||
        !Platform->PanelPowered || AppleDisplayRtkitPlatformIrqlTooHigh()) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    Platform->BrightnessDac = BrightnessDac;
    Platform->BrightnessUpdatePending = TRUE;
    return AppleDisplayRtkitPlatformPublishSurfaceTransaction(
        Platform, Platform->CurrentSurfaceDva,
        Platform->CurrentSurfaceStride, Platform->CurrentSurfaceWidth,
        Platform->CurrentSurfaceHeight, Platform->CurrentSurfaceToken, TRUE,
        &SwapId);
}

VOID AppleDisplayRtkitPlatformSetSwapEventCallback(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_opt_ PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK Callback,
    _In_opt_ PVOID Context)
{
    if (Platform == NULL)
        return;
    Platform->SwapEventContext = Context;
    Platform->SwapEventCallback = Callback;
}

static NTSTATUS AppleDisplayIbootGetSelectedMode(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, BOOLEAN Timing,
    uint32_t ExpectedCount,
    _Out_writes_bytes_(SelectedSize) uint8_t *Selected,
    size_t SelectedSize)
{
    uint8_t Request[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    uint8_t *Response;
    const uint8_t *Payload;
    size_t ResponseSize = 0;
    size_t PayloadSize;
    uint32_t Count;
    uint32_t Op;
    NTSTATUS Status;
    int PolicyStatus;

    if (Selected == NULL ||
        (Timing && SelectedSize != ASI_DCP_TIMING_MODE_SIZE) ||
        (!Timing && SelectedSize != ASI_DCP_COLOR_MODE_SIZE)) {
        return STATUS_INVALID_PARAMETER;
    }
    Response = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                               ASI_DCP_IB_RXBUF_LEN,
                               APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Response == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (Timing) {
        Op = ASI_DCP_IB_OP_GET_TIMING_MODES;
        (void)asi_dcp_ib_get_timing_modes_pack(Request);
    } else {
        Op = ASI_DCP_IB_OP_GET_COLOR_MODES;
        (void)asi_dcp_ib_get_color_modes_pack(Request);
    }
    Status = AppleDisplayIbootCommand(
        Platform, Op, Request, sizeof(Request), Response,
        ASI_DCP_IB_RXBUF_LEN, &ResponseSize);
    if (!NT_SUCCESS(Status)) {
        ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return Status;
    }
    if (ResponseSize < ASI_DCP_IB_RXHDR_SIZE +
                           ASI_DCP_MODES_RESP_HDR_SIZE) {
        ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Payload = Response + ASI_DCP_IB_RXHDR_SIZE;
    PayloadSize = ResponseSize - ASI_DCP_IB_RXHDR_SIZE;
    if ((Timing ? asi_dcp_ib_timing_modes_count_parse(
                      Payload, PayloadSize, &Count)
                : asi_dcp_ib_color_modes_count_parse(
                      Payload, PayloadSize, &Count)) != ASI_DCP_OK ||
        Count != ExpectedCount) {
        ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    if (Timing) {
        uint32_t TargetFps = Platform->DcpepReady &&
                                     Platform->Fixed120Enabled
                                 ? asi_dcp_target_fps_16_16(
                                       Platform->SurfaceWidth,
                                       Platform->SurfaceHeight)
                                 : (60u << 16);
        uint32_t SelectedFps = 0;

        PolicyStatus = asi_dcp_iboot_select_timing(
            Payload, PayloadSize, Platform->SurfaceWidth,
            Platform->SurfaceHeight, TargetFps, Selected, &SelectedFps);
        if (PolicyStatus == ASI_DCP_IBOOT_POLICY_OK &&
            SelectedFps != TargetFps) {
            /* Nearest is useful selection policy, but it is not sufficient for
             * a fixed-rate WDDM contract.  Fail closed before SET_MODE rather
             * than letting the advertised target drift from the panel. */
            PolicyStatus = ASI_DCP_IBOOT_POLICY_ERR_RANGE;
        }
        if (PolicyStatus == ASI_DCP_IBOOT_POLICY_OK)
            Platform->SelectedTimingFps16_16 = SelectedFps;
    } else {
        PolicyStatus = asi_dcp_iboot_select_color(
            Payload, PayloadSize, Selected);
    }
    ExFreePoolWithTag(Response, APPLE_DISPLAY_RTKIT_POOL_TAG);
    return PolicyStatus == ASI_DCP_IBOOT_POLICY_OK
               ? STATUS_SUCCESS
               : STATUS_GRAPHICS_MODE_NOT_PINNED;
}

static NTSTATUS AppleDisplayIbootSetMode(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    const uint8_t Timing[ASI_DCP_TIMING_MODE_SIZE],
    const uint8_t Color[ASI_DCP_COLOR_MODE_SIZE])
{
    uint8_t Request[ASI_DCP_IB_SET_MODE_MSG_SIZE];
    NTSTATUS Status;
    LARGE_INTEGER Delay;

    (void)asi_dcp_ib_set_mode_pack(Timing, Color, Request);
    Status = AppleDisplayIbootCommandNoPayload(
        Platform, ASI_DCP_IB_OP_SET_MODE, Request, sizeof(Request));
    if (!NT_SUCCESS(Status)) {
        Delay.QuadPart = -5000000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        Status = AppleDisplayIbootCommandNoPayload(
            Platform, ASI_DCP_IB_OP_SET_MODE, Request,
            sizeof(Request));
    }
    return Status;
}

NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ BOOLEAN Power)
{
    NTSTATUS Status;

    if (Platform == NULL || !Platform->Initialized || !Platform->Booted ||
        !Platform->IbootReady || AppleDisplayRtkitPlatformIrqlTooHigh()) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(Platform)) {
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Power = Power != FALSE ? TRUE : FALSE;
    if (Platform->PanelPowered == Power) {
        return STATUS_SUCCESS;
    }
    Status = AppleDisplayIbootSetPower(Platform, Power);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Power) {
        LARGE_INTEGER Delay;

        Delay.QuadPart = -1000000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        Status = AppleDisplayIbootSetSurface(
            Platform, Platform->SurfaceDva, Platform->SurfaceStride,
            Platform->SurfaceWidth, Platform->SurfaceHeight);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Platform->CurrentSurfaceToken = 0;
        Platform->CurrentSurfaceDva = Platform->SurfaceDva;
        Platform->CurrentSurfaceStride = Platform->SurfaceStride;
        Platform->CurrentSurfaceWidth = Platform->SurfaceWidth;
        Platform->CurrentSurfaceHeight = Platform->SurfaceHeight;
    }
    Platform->PanelPowered = Power;
    Platform->RetirementBarrierReady = Power ? FALSE : TRUE;
    /* Asahi documents that DCP's brightness state becomes desynchronized on
     * every panel power change.  Preserve the desired DAC, but require a new
     * A408 before declaring it applied. */
    Platform->BrightnessUpdatePending = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformBoot(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint8_t Request[ASI_DCP_IB_HDR_ONLY_MSG_SIZE];
    uint8_t Response[ASI_DCP_IB_RXHDR_SIZE +
                     ASI_DCP_GET_HPD_RESP_SIZE];
    uint8_t Timing[ASI_DCP_TIMING_MODE_SIZE];
    uint8_t Color[ASI_DCP_COLOR_MODE_SIZE];
    size_t ResponseSize;
    uint32_t ReplyOp;
    uint32_t ReplyLength;
    uint32_t EffectiveRefreshHz;
    ULONG Attempt;
    bool Hpd;
    int CoreStatus;
    NTSTATUS Status;

    if (Platform == NULL || !Platform->Initialized || Platform->Booted ||
        !Platform->SurfaceConfigured ||
        AppleDisplayRtkitPlatformIrqlTooHigh()) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (void)InterlockedExchange(&Platform->Crashed, 0);
    Platform->SelectedTimingFps16_16 = 0;
    Platform->DcpepReady = FALSE;
    Platform->DcpepInitStatus = STATUS_NOT_SUPPORTED;
    Platform->BootAttempted = TRUE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_RTKIT;
    CoreStatus = asi_dcp_rtkit_transport_boot(&Platform->Transport);
    if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
        return STATUS_IO_TIMEOUT;
    }
    Platform->Booted = TRUE;

    /*
     * Start dcpep at the same protocol boundary as the reference client:
     * immediately after RTKit boot and before AFK/iBoot service discovery.
     * m1n1's DCPClient starts endpoint 0x37 and completes SetShmem before it
     * waits for the system service (proxyclient/experiments/dcp.py:113-116).
     *
     * The earlier Windows implementation used this ordering with RTKit's
     * generic 4096-poll budget, which amounted to only a few milliseconds and
     * made a healthy asynchronous endpoint look racy.  The dcpep runtime now
     * has a real 500-ms elapsed-time budget and services interleaved callbacks,
     * so delaying endpoint startup until after power/HPD is both unnecessary
     * and observably wrong on J414s: the late-started endpoint's first message
     * was not a valid fresh InitComplete and direct scanout stayed disabled.
     *
     * Keep dcpep optional during bring-up.  Failure retains its exact status
     * and the proven fixed-60-Hz iBoot path still completes.
     */
    CoreStatus = ntasi_rtkit_runtime_start_endpoint(
        &Platform->Transport.rtkit, ASI_DCPEP_ENDPOINT);
    if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
        Platform->DcpepInitStatus = STATUS_NOT_FOUND;
    } else {
        CoreStatus = asi_dcp_rtkit_transport_allocate_application(
            &Platform->Transport, ASI_DCPEP_ENDPOINT,
            ASI_DCPEP_SHMEM_SIZE, &Platform->DcpepShared);
        if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
            Platform->DcpepInitStatus = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            Platform->DcpepAllocated = TRUE;
            CoreStatus = asi_dcp_dcpep_runtime_init(
                &Platform->Dcpep, &Platform->Transport.rtkit,
                (uint8_t *)Platform->DcpepShared.cpu_address,
                Platform->DcpepShared.size,
                Platform->DcpepShared.device_address,
                &AppleDisplayDcpepOps, Platform);
            if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
                CoreStatus =
                    asi_dcp_dcpep_runtime_initialize(&Platform->Dcpep);
            }
            Platform->DcpepInitStatus =
                AppleDisplayDcpepRuntimeStatus(CoreStatus);
            if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
                Platform->DcpepReady = TRUE;
            } else {
                asi_dcp_dcpep_runtime_stop(&Platform->Dcpep);
            }
        }
    }
    if (!Platform->DcpepReady) {
        DbgPrintEx(
            DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
            "AppleDisplay: dcpep unavailable ntstatus=%08x core=%d; "
            "using 60 Hz iBoot path\n",
            (ULONG)Platform->DcpepInitStatus, CoreStatus);
    }

    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_ENDPOINT;
    CoreStatus = ntasi_rtkit_runtime_start_endpoint(
        &Platform->Transport.rtkit, ASI_DCP_IB_ENDPOINT);
    if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_AFK_START;
    if (asi_dcp_afk_transport_start(&Platform->IbootAfk) !=
        NTASI_AFK_RUNTIME_OK) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_AFK_HANDSHAKE;
    if (!NT_SUCCESS(AppleDisplayPumpAfk(Platform,
                                        NTASI_AFK_STATE_STARTED))) {
        return STATUS_IO_TIMEOUT;
    }
    Platform->IbootAfkStarted = TRUE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_SERVICE;
    CoreStatus = asi_dcp_iboot_runtime_discover(&Platform->Iboot);
    if (CoreStatus != ASI_DCP_IBOOT_RUNTIME_OK) {
        return CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT
                   ? STATUS_IO_TIMEOUT
                   : STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_POWER;
    Status = AppleDisplayIbootSetPower(Platform, TRUE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Platform->CurrentSurfaceToken = 0;
    Platform->CurrentSurfaceDva = Platform->SurfaceDva;
    Platform->CurrentSurfaceStride = Platform->SurfaceStride;
    Platform->CurrentSurfaceWidth = Platform->SurfaceWidth;
    Platform->CurrentSurfaceHeight = Platform->SurfaceHeight;
    Platform->BrightnessUpdatePending = TRUE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_HPD;
    for (Attempt = 0; Attempt < APPLE_DISPLAY_HPD_RETRY_COUNT; Attempt++) {
        LARGE_INTEGER Delay;

        (void)asi_dcp_ib_get_hpd_pack(Request);
        ResponseSize = 0;
        CoreStatus = asi_dcp_iboot_runtime_command(
            &Platform->Iboot, ASI_DCP_IB_OP_GET_HPD, Request,
            sizeof(Request), Response, sizeof(Response), &ResponseSize);
        if (CoreStatus != ASI_DCP_IBOOT_RUNTIME_OK ||
            asi_dcp_ib_rxhdr_parse(Response, ResponseSize, &ReplyOp,
                                     &ReplyLength) != ASI_DCP_OK ||
            ReplyOp != ASI_DCP_IB_OP_GET_HPD ||
            ReplyLength != ResponseSize ||
            asi_dcp_ib_get_hpd_parse(
                Response + ASI_DCP_IB_RXHDR_SIZE,
                ResponseSize - ASI_DCP_IB_RXHDR_SIZE, &Hpd,
                &Platform->TimingCount,
                &Platform->ColorCount) != ASI_DCP_OK) {
            return CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT
                       ? STATUS_IO_TIMEOUT
                       : STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (Hpd && Platform->TimingCount != 0 &&
            Platform->ColorCount != 0) {
            break;
        }
        if (Attempt + 1u < APPLE_DISPLAY_HPD_RETRY_COUNT) {
            Delay.QuadPart = -1000000;
            (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
        }
    }
    if (!Hpd || Platform->TimingCount == 0 || Platform->ColorCount == 0) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_TIMING;
    Status = AppleDisplayIbootGetSelectedMode(
        Platform, TRUE, Platform->TimingCount, Timing, sizeof(Timing));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (asi_disp_j414s_refresh_from_selected_fps(
            Platform->SelectedTimingFps16_16,
            &EffectiveRefreshHz) != ASI_DISP_OK) {
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }
    CoreStatus = asi_disp_swap_begin_epoch(
        &Platform->Swap,
        EffectiveRefreshHz == ASI_DISP_J414S_REFRESH_HZ
            ? ASI_DISP_SWAP_FRAME_NS_120HZ
            : ASI_DISP_SWAP_FRAME_NS_60HZ);
    if (CoreStatus != ASI_DISP_SWAP_OK) {
        return CoreStatus == ASI_DISP_SWAP_ERR_STATE
                   ? STATUS_DEVICE_BUSY
                   : STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    asi_disp_swap_set_completion_source(
        &Platform->Swap, Platform->DcpepReady != FALSE);
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_COLOR;
    Status = AppleDisplayIbootGetSelectedMode(
        Platform, FALSE, Platform->ColorCount, Color, sizeof(Color));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_SET_MODE;
    Status = AppleDisplayIbootSetMode(Platform, Timing, Color);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Platform->DcpepReady) {
        Status = AppleDisplayDcpepSwapStart(Platform, &Platform->SwapId);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    {
        LARGE_INTEGER Delay;

        Delay.QuadPart = -1000000;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_SET_SURFACE;
    Status = AppleDisplayIbootSetSurface(
        Platform, Platform->SurfaceDva, Platform->SurfaceStride,
        Platform->SurfaceWidth, Platform->SurfaceHeight);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Platform->Hpd = Hpd ? TRUE : FALSE;
    Platform->IbootReady = TRUE;
    Platform->PanelPowered = TRUE;
    Platform->RetirementBarrierReady = FALSE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_READY;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformQuiesce(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    enum ntasi_afk_runtime_state AfkState;
    struct asi_disp_swap_event Events[ASI_DISP_SWAP_MAX_TRACKED];
    uint32_t EventCount;
    uint32_t EventIndex;
    int CoreStatus;

    if (Platform == NULL || !Platform->Initialized) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Platform->IbootAfkStarted) {
        AfkState = Platform->IbootAfk.afk.state;
        if (AfkState == NTASI_AFK_STATE_STARTED) {
            if (asi_dcp_afk_transport_shutdown(&Platform->IbootAfk) !=
                NTASI_AFK_RUNTIME_OK) {
                return STATUS_DEVICE_BUSY;
            }
            AfkState = Platform->IbootAfk.afk.state;
        }
        if (AfkState == NTASI_AFK_STATE_SHUTDOWN_SENT &&
            !NT_SUCCESS(AppleDisplayPumpAfk(
                Platform, NTASI_AFK_STATE_STOPPED))) {
            return STATUS_DEVICE_BUSY;
        }
        AfkState = Platform->IbootAfk.afk.state;
        if (AfkState != NTASI_AFK_STATE_STOPPED &&
            AfkState != NTASI_AFK_STATE_RESET) {
            return STATUS_DEVICE_BUSY;
        }
    }
    if (Platform->DcpepReady) {
        asi_dcp_dcpep_runtime_stop(&Platform->Dcpep);
        Platform->DcpepReady = FALSE;
    }
    if (Platform->Transport.rtkit.booted || Platform->Booted) {
        CoreStatus =
            asi_dcp_rtkit_transport_quiesce(&Platform->Transport);
    } else {
        /* A previous quiesce may have succeeded but retained pages after a
         * failed DART invalidation. Re-enter through release, not through a
         * second AP/IOP power transition. */
        CoreStatus = asi_dcp_rtkit_transport_release(
            &Platform->Transport);
    }
    if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
        return STATUS_DEVICE_BUSY;
    }
    if (Platform->IbootAfkInitialized) {
        (void)asi_dcp_iboot_runtime_mark_firmware_quiesced(
            &Platform->Iboot);
        if (asi_dcp_iboot_runtime_release(&Platform->Iboot) !=
            ASI_DCP_IBOOT_RUNTIME_OK) {
            return STATUS_DEVICE_BUSY;
        }
        (void)asi_dcp_afk_transport_mark_firmware_quiesced(
            &Platform->IbootAfk);
        if (asi_dcp_afk_transport_release(&Platform->IbootAfk) !=
            ASI_DCP_AFK_TRANSPORT_OK) {
            return STATUS_DEVICE_BUSY;
        }
    }
    /* Only the successful firmware-stop + RTKit barrier makes an uncertain
     * transaction's pages physically releasable. */
    EventCount = 0;
    if (Platform->RetirementBarrierReady) {
        EventCount = asi_disp_swap_quiesce(
            &Platform->Swap, ASI_DISP_SWAP_ABANDON_DEADLINE, Events,
            ASI_DISP_SWAP_MAX_TRACKED);
    }
    if (EventCount > ASI_DISP_SWAP_MAX_TRACKED)
        EventCount = ASI_DISP_SWAP_MAX_TRACKED;
    for (EventIndex = 0; EventIndex < EventCount; EventIndex++)
        AppleDisplayRtkitPlatformNotifySwap(Platform, &Events[EventIndex]);
    Platform->IbootAfkStarted = FALSE;
    Platform->Booted = FALSE;
    Platform->IbootReady = FALSE;
    Platform->DcpepAllocated = FALSE;
    Platform->SwapId = 0;
    Platform->Hpd = FALSE;
    Platform->TimingCount = 0;
    Platform->ColorCount = 0;
    Platform->SelectedTimingFps16_16 = 0;
    Platform->PanelPowered = FALSE;
    Platform->BrightnessUpdatePending = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    int CoreStatus;
    NTSTATUS Status;

    if (Platform == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Platform->Initialized) {
        RtlZeroMemory(Platform, sizeof(*Platform));
        return STATUS_SUCCESS;
    }
    Status = AppleDisplayRtkitPlatformQuiesce(Platform);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    CoreStatus = asi_dcp_rtkit_transport_release(&Platform->Transport);
    if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK) {
        return STATUS_DEVICE_BUSY;
    }
    RtlZeroMemory(Platform, sizeof(*Platform));
    return STATUS_SUCCESS;
}
