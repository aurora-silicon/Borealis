/* SPDX-License-Identifier: MIT */
#include "AppleDisplayRtkitPlatform.h"
#include "AppleDisplayDcpResourceCore.h"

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
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(1);
    return 0;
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
    uint32_t SwapId;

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
        (void)asi_disp_swap_completed(&Platform->Swap, Complete.swap_id,
                                        AppleDisplayNowNs(), NULL);
        return 0;
    }
    if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_ABORT_TAG, 4) == 4) {
        if (asi_dcpep_swap_abort_parse(Input, InputLength, &SwapId) !=
            ASI_DCPEP_OK) {
            return -1;
        }
        (void)asi_disp_swap_abandoned(&Platform->Swap, SwapId,
                                        ASI_DISP_SWAP_ABANDON_ABORTED);
        return 0;
    }
    return -1;
}

static const struct asi_dcp_dcpep_runtime_ops AppleDisplayDcpepOps = {
    AppleDisplayDcpepPump,
    AppleDisplayDcpepOtherApplication,
    AppleDisplayDcpepCallback,
};

static NTSTATUS AppleDisplayDcpepSwapStart(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint8_t Request[ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE];
    uint8_t Response[ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE];
    uint32_t Ret;
    int CoreStatus;

    if (asi_dcpep_swap_start_v13_5_pack(0, Request) != ASI_DCPEP_OK) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    CoreStatus = asi_dcp_dcpep_runtime_call(
        &Platform->Dcpep, "A407", Request, sizeof(Request), sizeof(Response),
        Response, sizeof(Response));
    if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK ||
        asi_dcpep_swap_start_v13_5_response_parse(
            Response, sizeof(Response), &Platform->SwapId, &Ret) !=
            ASI_DCPEP_OK ||
        Ret != 0) {
        return CoreStatus == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT
                   ? STATUS_IO_TIMEOUT
                   : STATUS_DEVICE_PROTOCOL_ERROR;
    }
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
                                     ASI_DISP_SWAP_FRAME_NS_120HZ) !=
        ASI_DISP_SWAP_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Platform->CpuRegisters = RegisterBase + ASI_DISP_DCP_ASC_CPU_OFFSET;
    Platform->CpuRegisterLength = ASI_DISP_DCP_ASC_CPU_LENGTH;
    Platform->MailboxRegisters =
        RegisterBase + ASI_DISP_DCP_MAILBOX_OFFSET;
    Platform->MailboxRegisterLength = ASI_DISP_DCP_MAILBOX_LENGTH;
    Platform->Dart = Dart;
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
    Platform->SurfaceConfigured = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayIbootCommandNoPayload(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform, uint32_t Op,
    const uint8_t *Request, size_t RequestSize)
{
    uint8_t Response[ASI_DCP_IB_RXHDR_SIZE];
    size_t ResponseSize = 0;
    int CoreStatus;

    CoreStatus = asi_dcp_iboot_runtime_command(
        &Platform->Iboot, Op, Request, RequestSize, Response,
        sizeof(Response), &ResponseSize);
    if (CoreStatus == ASI_DCP_IBOOT_RUNTIME_ERR_TIMEOUT) {
        return STATUS_IO_TIMEOUT;
    }
    if (CoreStatus != ASI_DCP_IBOOT_RUNTIME_OK ||
        ResponseSize != sizeof(Response)) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return STATUS_SUCCESS;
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

NTSTATUS AppleDisplayRtkitPlatformPublishSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height)
{
    uint64_t MinimumStride;

    if (Platform == NULL || !Platform->Initialized || !Platform->Booted ||
        !Platform->IbootReady || !Platform->PanelPowered ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || DeviceAddress == 0 ||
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
    if (Platform->DcpepReady) {
        uint8_t Request[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE];
        uint8_t Response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE];
        struct asi_dcpep_swap_submit_v13_5 Config = {
            .swap_id = Platform->SwapId,
            .surface_id = 3u,
            .surface_iova = DeviceAddress,
            .width = Width,
            .height = Height,
            .stride = Stride,
            .use_timestamps = asi_dcpep_j414s_uses_timestamps(
                Width, Height, 120u),
            .timestamp = 120u,
        };
        uint8_t OutBool;
        uint32_t OpaqueOut;
        uint32_t Ret;
        int CoreStatus;

        if (asi_dcpep_swap_submit_v13_5_pack(&Config, Request) !=
            ASI_DCPEP_OK) {
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        }
        /* Record the submission BEFORE the call: D589 for this swap can be
         * delivered from inside it, and a completion the tracker has no
         * submission for loses its flip-time correction. */
        (void)asi_disp_swap_submitted(&Platform->Swap, Platform->SwapId,
                                        DeviceAddress, AppleDisplayNowNs());
        CoreStatus = asi_dcp_dcpep_runtime_call(
            &Platform->Dcpep, "A408", Request, sizeof(Request),
            sizeof(Response), Response, sizeof(Response));
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_ERR_TIMEOUT) {
            (void)asi_disp_swap_abandoned(&Platform->Swap, Platform->SwapId,
                                            ASI_DISP_SWAP_ABANDON_DEADLINE);
            return STATUS_IO_TIMEOUT;
        }
        if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK ||
            asi_dcpep_swap_submit_v13_5_response_parse(
                Response, sizeof(Response), &OutBool, &OpaqueOut, &Ret) !=
                ASI_DCPEP_OK) {
            (void)asi_disp_swap_abandoned(&Platform->Swap, Platform->SwapId,
                                            ASI_DISP_SWAP_ABANDON_REJECTED);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        UNREFERENCED_PARAMETER(OutBool);
        UNREFERENCED_PARAMETER(OpaqueOut);
        if (Ret != 0) {
            /* Asahi: a non-zero A408 return means "we'll never get a swap
             * complete event" (iomfb_template.c:1133-1143). Reaching a
             * terminal state here is what stops a present waiting forever. */
            (void)asi_disp_swap_abandoned(&Platform->Swap, Platform->SwapId,
                                            ASI_DISP_SWAP_ABANDON_REJECTED);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        return STATUS_SUCCESS;
    }
    return AppleDisplayIbootSetSurface(
        Platform, DeviceAddress, Stride, Width, Height);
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
        uint32_t TargetFps = Platform->DcpepReady
                                 ? asi_dcp_target_fps_16_16(
                                       Platform->SurfaceWidth,
                                       Platform->SurfaceHeight)
                                 : (60u << 16);

        PolicyStatus = asi_dcp_iboot_select_timing(
            Payload, PayloadSize, Platform->SurfaceWidth,
            Platform->SurfaceHeight, TargetFps, Selected);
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
        !Platform->IbootReady || KeGetCurrentIrql() != PASSIVE_LEVEL) {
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
    }
    Platform->PanelPowered = Power;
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
    ULONG Attempt;
    bool Hpd;
    int CoreStatus;
    NTSTATUS Status;

    if (Platform == NULL || !Platform->Initialized || Platform->Booted ||
        !Platform->SurfaceConfigured ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    (void)InterlockedExchange(&Platform->Crashed, 0);
    Platform->BootAttempted = TRUE;
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_RTKIT;
    CoreStatus = asi_dcp_rtkit_transport_boot(&Platform->Transport);
    if (CoreStatus != NTASI_RTKIT_RUNTIME_OK) {
        return STATUS_IO_TIMEOUT;
    }
    Platform->Booted = TRUE;

    /* dcpep is the path that carries Asahi's timestamp workaround.  Keep it
     * optional during bring-up so an endpoint-map revision can still leave
     * the iBoot 60 Hz path usable; mode selection below only requests 120 Hz
     * after this handshake has completed. */
    CoreStatus = ntasi_rtkit_runtime_start_endpoint(
        &Platform->Transport.rtkit, ASI_DCPEP_ENDPOINT);
    if (CoreStatus == NTASI_RTKIT_RUNTIME_OK &&
        asi_dcp_rtkit_transport_allocate_application(
            &Platform->Transport, ASI_DCPEP_ENDPOINT,
            ASI_DCPEP_SHMEM_SIZE, &Platform->DcpepShared) ==
            ASI_DCP_RTKIT_TRANSPORT_OK) {
        Platform->DcpepAllocated = TRUE;
        CoreStatus = asi_dcp_dcpep_runtime_init(
            &Platform->Dcpep, &Platform->Transport.rtkit,
            (uint8_t *)Platform->DcpepShared.cpu_address,
            Platform->DcpepShared.size, Platform->DcpepShared.device_address,
            &AppleDisplayDcpepOps, Platform);
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
            CoreStatus = asi_dcp_dcpep_runtime_initialize(&Platform->Dcpep);
        }
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_OK) {
            Platform->DcpepReady = TRUE;
        } else {
            asi_dcp_dcpep_runtime_stop(&Platform->Dcpep);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplay: dcpep unavailable status=%d; "
                       "using 60 Hz iBoot path\n",
                       CoreStatus);
        }
    } else {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                   "AppleDisplay: dcpep endpoint unavailable; using 60 Hz "
                   "iBoot path\n");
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
            ReplyLength + ASI_DCP_IB_RXHDR_SIZE != ResponseSize ||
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
        Status = AppleDisplayDcpepSwapStart(Platform);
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
    Platform->BootStage = APPLE_DISPLAY_DCP_BOOT_READY;
    return STATUS_SUCCESS;
}

NTSTATUS AppleDisplayRtkitPlatformQuiesce(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    enum ntasi_afk_runtime_state AfkState;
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
    Platform->IbootAfkStarted = FALSE;
    Platform->Booted = FALSE;
    Platform->IbootReady = FALSE;
    Platform->DcpepAllocated = FALSE;
    Platform->SwapId = 0;
    Platform->Hpd = FALSE;
    Platform->TimingCount = 0;
    Platform->ColorCount = 0;
    Platform->PanelPowered = FALSE;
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
