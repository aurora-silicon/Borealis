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
    if (Status != NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
        return -1;
    }
    /*
     * IOMFB mode shares the one mailbox FIFO between two live endpoints, so
     * a dcpep word can surface while an iboot command is being pumped: a
     * steady-state client callback (D209 get_time, D576 hotplug) after a
     * successful open, or the tail of an abandoned storm after a failed
     * one.  Failing the iboot command over it would let the optional
     * endpoint poison the proven one; dropping it would leave DCP waiting
     * on an un-ACKed callback.  Dispatch it to the client instead.  In the
     * default IBOOT mode IomfbClientActive is never set and this path is
     * byte-for-byte the old behavior.
     */
#if AGXW_ENABLE_IOMFB_CLIENT
    if (Message.endpoint == ASI_DCPEP_ENDPOINT &&
        Platform->IomfbClientActive &&
        Platform->Dcpep.initialized != 0 &&
        Platform->Dcpep.call_pending == 0) {
        return asi_dcp_dcpep_runtime_dispatch(&Platform->Dcpep,
                                              Message.payload) < 0
                   ? -1
                   : 0;
    }
#endif
    if (Message.endpoint != ASI_DCP_IB_ENDPOINT ||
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

/* ---- IOMFB AP-client platform glue ----
 *
 * Only reached when Platform->DcpClientMode == IOMFB.  The default IBOOT path
 * never constructs the client, never registers these ops, and never sets
 * IomfbClientActive, so a default boot is byte-for-byte the proven endpoint
 * 0x23 path.
 */

/* One on-demand DART mapping the boot storm's memory callbacks own.  Released
 * only after firmware quiesce (DCP may reference the buffer until then). */
typedef struct _APPLE_DISPLAY_IOMFB_MAPPING {
    BOOLEAN Used;
    BOOLEAN IsAllocation; /* TRUE: alloc_map (owns physical); FALSE: map_physical */
    struct asi_dcp_rtkit_page_allocation Allocation;
    uint64_t Iova;
    uint64_t MappedLength;
} APPLE_DISPLAY_IOMFB_MAPPING, *PAPPLE_DISPLAY_IOMFB_MAPPING;

/* 128 memdescs (ASI_DCP_IOMFB_MAX_MEMDESC) + up to 8 register mappings. */
#define APPLE_DISPLAY_IOMFB_MAPPING_CAPACITY \
    (ASI_DCP_IOMFB_MAX_MEMDESC + ASI_DCP_IOMFB_MAX_DISP_REGISTERS)

/*
 * The pmgr bandwidth-scratch window (t602x-die0.dtsi:220-224 pmgr_dcp
 * `reg = <0x2 0x8e3d0000 0x0 0x4000>`).  It is NOT one of the DCP MMIO
 * resources this driver owns; it is only ever named as the physical address
 * DCP's D3 rt_bandwidth reply carries (Asahi dcp.c:794-818), so its base is a
 * constant here.  The scratch offset 0x1208 comes from the dcp node's
 * `apple,bw-scratch = <&pmgr_dcp 0 4 0x1208>` (t602x-die0.dtsi:627).
 *
 * UNVERIFIED against a live J414s dcpep trace: neither m1n1's t600x nor
 * Asahi's generic parse pins these exact numbers for t6020.  If wrong, D3
 * hands DCP a bad scratch address; the effect at bring-up is unknown, so
 * this is flagged as a guess.
 */
#define APPLE_DISPLAY_IOMFB_PMGR_DCP_BASE UINT64_C(0x28e3d0000)
#define APPLE_DISPLAY_IOMFB_PMGR_DCP_LENGTH UINT64_C(0x4000)
#define APPLE_DISPLAY_IOMFB_BW_SCRATCH_OFFSET 0x1208u

/*
 * Silence tolerance during the A401 boot storm, in CONSECUTIVE quiet polls.
 *
 * This is a progress watchdog, NOT a time bound.  Each quiet poll's "100 us"
 * KeDelayExecutionThread sleep cannot expire before the next system clock
 * interrupt, so its real length is one clock tick -- 1 to 15.625 ms
 * depending on the active timer resolution.  20000 quiet polls is therefore
 * anywhere from ~20 s to ~5 minutes of tolerated silence, and the runtime's
 * 50x absolute ceiling on top of that reaches HOURS per call.  That
 * miscounting is exactly what hung boot on the first IOMFB hardware attempt
 * (all 10 CPUs idle in KiIdleLoop, StartDevice never returning).  The
 * wall-clock authority over the whole chain is
 * APPLE_DISPLAY_IOMFB_OPEN_DEADLINE_US below; the quiet budget only exists
 * to fail a silent call FASTER than the chain deadline would.
 */
#define APPLE_DISPLAY_IOMFB_OPEN_QUIET_POLLS 20000u

/*
 * HARD WALL-CLOCK DEADLINE for the entire A401..A411 bring-up chain,
 * including the nested D120 boot chain and every callback serviced along the
 * way.  One timestamp is taken before A401 and the ABSOLUTE deadline is
 * armed in the dcpep runtime, which tests it on every wait iteration of
 * every (nested) call, so per-call and per-nesting budgets cannot compound.
 *
 * 4 seconds: Asahi's full iomfb_start with the boot storm completes in
 * hundreds of milliseconds on this hardware class, and 4 s is 8x the dcpep
 * InitComplete ceiling (500 ms) -- a chain that has not finished by then is
 * not going to.  Together with the 500 ms settle drain below, a failed
 * IOMFB bring-up can add at most ~4.5 s to boot, whatever DCP does or does
 * not send, and the default IBOOT mode never arms any of this.
 */
#define APPLE_DISPLAY_IOMFB_OPEN_DEADLINE_US (4u * 1000u * 1000u)

/* After a failed open, keep answering whatever DCP is still sending for at
 * most this long (or until it goes quiet), so the firmware is not left
 * mid-transaction while the iboot endpoint takes over the panel. */
#define APPLE_DISPLAY_IOMFB_SETTLE_BUDGET_US (500u * 1000u)
/* Back-to-back empty polls that count as "DCP has gone quiet". */
#define APPLE_DISPLAY_IOMFB_SETTLE_QUIET_POLLS 10u

static PAPPLE_DISPLAY_IOMFB_MAPPING AppleDisplayIomfbMappingSlot(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint32_t i;

    if (Platform->IomfbMappings == NULL)
        return NULL;
    for (i = 0; i < Platform->IomfbMappingCapacity; i++) {
        if (!Platform->IomfbMappings[i].Used)
            return &Platform->IomfbMappings[i];
    }
    return NULL;
}

static int AppleDisplayIomfbOpsCall(void *Opaque, const char Tag[4],
                                    const void *Input, uint32_t InputLength,
                                    uint32_t OutputLength, uint8_t *Output,
                                    size_t OutputCapacity)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    return asi_dcp_dcpep_runtime_call(&Platform->Dcpep, Tag, Input,
                                        InputLength, OutputLength, Output,
                                        OutputCapacity) ==
                   ASI_DCP_DCPEP_RUNTIME_OK
               ? 0
               : -1;
}

static int AppleDisplayIomfbOpsAllocMap(void *Opaque, uint64_t Size,
                                        uint64_t *Dva, void **Cookie)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot;
    uint64_t Iova = 0;
    size_t Aligned;

    if (Dva == NULL || Cookie == NULL || Size == 0 ||
        Size > SIZE_MAX - (NTASI_DART_PAGE_SIZE - 1u)) {
        return -1;
    }
    Slot = AppleDisplayIomfbMappingSlot(Platform);
    if (Slot == NULL)
        return -1;
    Aligned = (size_t)((Size + (NTASI_DART_PAGE_SIZE - 1u)) &
                       ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u));
    RtlZeroMemory(&Slot->Allocation, sizeof(Slot->Allocation));
    if (AppleDisplayRtkitAllocatePages(Platform, ASI_DCPEP_ENDPOINT, Aligned,
                                       NTASI_DART_PAGE_SIZE,
                                       &Slot->Allocation) != 0) {
        return -1;
    }
    if (ntasi_dart_handoff_map_pages(&Platform->Dart->Runtime,
                                     Slot->Allocation.physical_pages,
                                     Slot->Allocation.page_count, &Iova) != 0) {
        AppleDisplayRtkitReleasePages(Platform, ASI_DCPEP_ENDPOINT,
                                      &Slot->Allocation);
        return -1;
    }
    Slot->Used = TRUE;
    Slot->IsAllocation = TRUE;
    Slot->Iova = Iova;
    Slot->MappedLength = Aligned;
    Platform->IomfbMappingCount++;
    *Dva = Iova;
    *Cookie = Slot;
    return 0;
}

static int AppleDisplayIomfbOpsMapPhysical(void *Opaque, uint64_t Physical,
                                           uint64_t Size, uint64_t *Dva,
                                           void **Cookie)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot;
    uint64_t *Pages = NULL;
    uint64_t Iova = 0;
    uint64_t Aligned;
    uint64_t PageCount;
    uint64_t Index;

    if (Dva == NULL || Cookie == NULL || Size == 0 ||
        (Physical & (NTASI_DART_PAGE_SIZE - 1u)) != 0) {
        return -1;
    }
    Slot = AppleDisplayIomfbMappingSlot(Platform);
    if (Slot == NULL)
        return -1;
    Aligned = (Size + (NTASI_DART_PAGE_SIZE - 1u)) &
              ~((uint64_t)NTASI_DART_PAGE_SIZE - 1u);
    PageCount = Aligned / NTASI_DART_PAGE_SIZE;
    if (PageCount == 0 || PageCount > SIZE_MAX / sizeof(uint64_t))
        return -1;
    Pages = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                            (SIZE_T)(PageCount * sizeof(uint64_t)),
                            APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Pages == NULL)
        return -1;
    for (Index = 0; Index < PageCount; Index++)
        Pages[Index] = Physical + Index * NTASI_DART_PAGE_SIZE;
    if (ntasi_dart_handoff_map_pages(&Platform->Dart->Runtime, Pages,
                                     (size_t)PageCount, &Iova) != 0) {
        ExFreePoolWithTag(Pages, APPLE_DISPLAY_RTKIT_POOL_TAG);
        return -1;
    }
    ExFreePoolWithTag(Pages, APPLE_DISPLAY_RTKIT_POOL_TAG);
    Slot->Used = TRUE;
    Slot->IsAllocation = FALSE;
    RtlZeroMemory(&Slot->Allocation, sizeof(Slot->Allocation));
    Slot->Iova = Iova;
    Slot->MappedLength = Aligned;
    Platform->IomfbMappingCount++;
    *Dva = Iova;
    *Cookie = Slot;
    return 0;
}

static void AppleDisplayIomfbOpsReleaseMapping(void *Opaque, void *Cookie)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;
    PAPPLE_DISPLAY_IOMFB_MAPPING Slot = Cookie;

    if (Slot == NULL || !Slot->Used)
        return;
    (void)ntasi_dart_handoff_unmap(&Platform->Dart->Runtime, Slot->Iova,
                                    Slot->MappedLength);
    if (Slot->IsAllocation) {
        AppleDisplayRtkitReleasePages(Platform, ASI_DCPEP_ENDPOINT,
                                      &Slot->Allocation);
    }
    RtlZeroMemory(Slot, sizeof(*Slot));
    if (Platform->IomfbMappingCount != 0)
        Platform->IomfbMappingCount--;
}

static uint64_t AppleDisplayIomfbOpsWallClockMs(void *Opaque)
{
    ULONG64 Now = 0;

    UNREFERENCED_PARAMETER(Opaque);
    /* Milliseconds since the UNIX epoch.  100-ns ticks since 1601-01-01; the
     * constant converts that epoch to 1970-01-01 (11644473600 s).  Asahi uses
     * ktime_get_real (iomfb_template.c:706-710).
     *
     * KeQuerySystemTime, not KeQuerySystemTimePrecise: the latter is a real
     * ntoskrnl import that this kernel does not resolve, and an unresolvable
     * import fails the WHOLE driver image at load time -- measured as
     * CM_PROB_DRIVER_FAILED_LOAD with Kernel-PnP status 0xC000026C
     * (STATUS_DRIVER_UNABLE_TO_LOAD), which takes the GPU out entirely.
     * KeQuerySystemTime reads KUSER_SHARED_DATA inline and imports nothing.
     * Its ~15.6 ms granularity is irrelevant here: DCP's get_time callback
     * wants a wall clock, not a scheduling-grade timestamp. */
    KeQuerySystemTime((PLARGE_INTEGER)&Now);
    return (uint64_t)Now / 10000u - UINT64_C(11644473600000);
}

static int AppleDisplayIomfbOpsChunkAlloc(void *Opaque, size_t Size,
                                          void **Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer == NULL || Size == 0)
        return -1;
    *Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, Size,
                              APPLE_DISPLAY_RTKIT_POOL_TAG);
    return *Buffer != NULL ? 0 : -1;
}

static void AppleDisplayIomfbOpsChunkFree(void *Opaque, void *Buffer)
{
    UNREFERENCED_PARAMETER(Opaque);
    if (Buffer != NULL)
        ExFreePoolWithTag(Buffer, APPLE_DISPLAY_RTKIT_POOL_TAG);
}

/* Bring-up breadcrumb: forwarded to the device layer, which persists it to
 * the driver key and flushes BEFORE the named call is issued.  A hung
 * bring-up therefore leaves the dying step readable on the next boot. */
static void AppleDisplayIomfbOpsNote(void *Opaque, uint32_t Chain,
                                     uint32_t Step)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform = Opaque;

    if (Platform != NULL && Platform->IomfbBreadcrumb != NULL) {
        Platform->IomfbBreadcrumb(Platform->IomfbBreadcrumbContext, Chain,
                                  Step);
    }
}

static const struct asi_dcp_iomfb_ops AppleDisplayIomfbOps = {
    AppleDisplayIomfbOpsCall,
    AppleDisplayIomfbOpsAllocMap,
    AppleDisplayIomfbOpsMapPhysical,
    AppleDisplayIomfbOpsReleaseMapping,
    NULL, /* map_piodma: disp0 stream 4 is not owned; D201 is rejected.
           * See summary -- flagged as a known gap, safe (open fails closed). */
    NULL, /* unmap_piodma */
    AppleDisplayIomfbOpsWallClockMs,
    AppleDisplayIomfbOpsChunkAlloc,
    AppleDisplayIomfbOpsChunkFree,
    AppleDisplayIomfbOpsNote,
};

/*
 * After a FAILED open, DCP may still be mid-storm: callbacks it has already
 * queued deserve answers, and the words it keeps sending must not later
 * surface in the shared mailbox FIFO to poison an iboot command.  Service
 * and acknowledge whatever arrives until DCP goes quiet, under an absolute
 * budget so this drain cannot itself extend boot meaningfully.  New AP
 * calls are impossible throughout: the runtime refuses them once the
 * deadline marked the channel dirty, and nothing here issues any.
 */
#if AGXW_ENABLE_IOMFB_CLIENT
static VOID AppleDisplayIomfbSettleAfterFailedOpen(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    uint64_t DeadlineUs = AppleDisplayDcpepNowUs(Platform) +
                          APPLE_DISPLAY_IOMFB_SETTLE_BUDGET_US;
    uint32_t QuietPolls = 0;

    while (QuietPolls < APPLE_DISPLAY_IOMFB_SETTLE_QUIET_POLLS) {
        int CoreStatus;

        if (AppleDisplayDcpepNowUs(Platform) >= DeadlineUs)
            break;
        CoreStatus = asi_dcp_dcpep_runtime_poll(&Platform->Dcpep);
        if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE) {
            QuietPolls++;
            if (AppleDisplayDcpepPump(Platform) != 0)
                break;
            continue;
        }
        if (CoreStatus < 0)
            break;
        QuietPolls = 0;
    }
}
#endif /* AGXW_ENABLE_IOMFB_CLIENT */

/*
 * Bring up the IOMFB AP client: allocate the mapping table, init the client
 * with the display-register inventory, then run the A401..A411 open chain.
 * On success the caller may set IomfbClientOpen (the dcpep present path is
 * gated on it).  On ANY failure this reverts every side effect and returns
 * an error so the caller keeps the proven iboot path fully intact.
 */
static NTSTATUS AppleDisplayIomfbClientBringUp(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    struct asi_dcp_iomfb_reg Regs[ASI_DCP_IOMFB_MAX_DISP_REGISTERS];
    uint32_t SavedQuiet;
#if AGXW_ENABLE_IOMFB_CLIENT
    uint64_t StartUs;
    uint64_t EndUs;
#endif
    int CoreStatus;

    if (Platform == NULL || !Platform->DcpepReady)
        return STATUS_INVALID_DEVICE_STATE;

    /*
     * Display-register index space DCP uses in D411 map_reg / D452
     * map_physical (Asahi dcp.c:870-899 dcp_get_disp_regs + t602x-die0.dtsi
     * reg-names "disp-0".."disp-3"):
     *   index 0 -> disp-0  (REG0, 0x388000000)
     *   index 1 -> disp-1  (REG1, 0x389320000)
     *   index 2 -> disp-2  (REG2, 0x389344000)
     *   index 3 -> disp-3  (REG3, 0x389800000)
     *   index 4 -> pmgr bandwidth scratch (not a DCP MMIO resource we own)
     * The DCP/DISP0 DART windows are deliberately NOT in this list: they are
     * IOMMU control, not display registers DCP maps for itself.
     */
    RtlZeroMemory(Regs, sizeof(Regs));
    Regs[0].base = ASI_DISP_DCP_REG0_BASE;
    Regs[0].length = ASI_DISP_DCP_REG0_LENGTH;
    Regs[1].base = ASI_DISP_DCP_REG1_BASE;
    Regs[1].length = ASI_DISP_DCP_REG1_LENGTH;
    Regs[2].base = ASI_DISP_DCP_REG2_BASE;
    Regs[2].length = ASI_DISP_DCP_REG2_LENGTH;
    Regs[3].base = ASI_DISP_DCP_REG3_BASE;
    Regs[3].length = ASI_DISP_DCP_REG3_LENGTH;
    Regs[4].base = APPLE_DISPLAY_IOMFB_PMGR_DCP_BASE;
    Regs[4].length = APPLE_DISPLAY_IOMFB_PMGR_DCP_LENGTH;

    Platform->IomfbMappings = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        (SIZE_T)APPLE_DISPLAY_IOMFB_MAPPING_CAPACITY *
            sizeof(APPLE_DISPLAY_IOMFB_MAPPING),
        APPLE_DISPLAY_RTKIT_POOL_TAG);
    if (Platform->IomfbMappings == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Platform->IomfbMappingCapacity = APPLE_DISPLAY_IOMFB_MAPPING_CAPACITY;
    Platform->IomfbMappingCount = 0;

    CoreStatus = asi_dcp_iomfb_client_init(
        &Platform->Iomfb, ASI_DCP_IOMFB_FW_V13_5, &AppleDisplayIomfbOps,
        Platform, Regs, 5u, 4u, APPLE_DISPLAY_IOMFB_BW_SCRATCH_OFFSET, true);
    if (CoreStatus != ASI_DCP_IOMFB_OK) {
        ExFreePoolWithTag(Platform->IomfbMappings,
                          APPLE_DISPLAY_RTKIT_POOL_TAG);
        Platform->IomfbMappings = NULL;
        Platform->IomfbMappingCapacity = 0;
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* Route the storm to the client, and give the outstanding A401 call a
     * generous silence budget while the storm plays out.  The silence budget
     * is a progress watchdog only; the wall-clock bound on the WHOLE chain
     * is the absolute deadline armed below, which every call -- outer or
     * nested -- tests on every wait iteration.  StartDevice runs this
     * synchronously on the PnP thread, so this deadline is precisely the
     * upper bound the feature can add to boot. */
    SavedQuiet = Platform->Dcpep.call_quiet_poll_limit;
    Platform->Dcpep.call_quiet_poll_limit = APPLE_DISPLAY_IOMFB_OPEN_QUIET_POLLS;
#if AGXW_ENABLE_IOMFB_CLIENT
    StartUs = AppleDisplayDcpepNowUs(Platform);
    Platform->Dcpep.call_deadline_us =
        StartUs + APPLE_DISPLAY_IOMFB_OPEN_DEADLINE_US;
#endif
    Platform->IomfbClientActive = TRUE;
    CoreStatus = asi_dcp_iomfb_client_open(&Platform->Iomfb);
#if AGXW_ENABLE_IOMFB_CLIENT
    Platform->Dcpep.call_deadline_us = 0;
#endif
    Platform->Dcpep.call_quiet_poll_limit = SavedQuiet;
#if AGXW_ENABLE_IOMFB_CLIENT
    EndUs = AppleDisplayDcpepNowUs(Platform);
    Platform->IomfbOpenElapsedMs =
        EndUs > StartUs ? (uint32_t)((EndUs - StartUs) / 1000u) : 0u;
#endif

    if (CoreStatus != ASI_DCP_IOMFB_OK) {
        /*
         * Fail SAFE -- which here means fail INERT, not fail-clean.  A401
         * was sent, so DCP may already scan out of or later touch the
         * buffers the boot storm mapped (the default framebuffer above
         * all); unmapping them under live firmware is exactly the kind of
         * half-teardown that faults the coprocessor and takes the working
         * panel with it.  So: keep every mapping, keep servicing callbacks
         * through the client (it answers the memory callbacks correctly
         * even after a failed chain), and simply never publish
         * IomfbClientOpen -- the dcpep present path stays closed and the
         * iboot path carries the panel.  Resources are reclaimed in
         * Quiesce, after the firmware-stop barrier proves DCP can no longer
         * reference them.
         *
         * Two additions close the gaps the first hardware attempt exposed:
         *
         *   1. Settle: answer whatever DCP is still sending (bounded) so
         *      the firmware is not abandoned mid-transaction and its late
         *      words cannot poison the iboot boot that follows.
         *   2. IomfbBringUpFailed: the boot-time A407 and every other
         *      optional dcpep call this boot would make are skipped.  If
         *      the failure was a deadline abandonment the runtime is
         *      already refusing calls on its own (channel_dirty): a late
         *      ACK of the abandoned packet must never complete a newer
         *      call with the wrong output.
         */
#if AGXW_ENABLE_IOMFB_CLIENT
        AppleDisplayIomfbSettleAfterFailedOpen(Platform);
        Platform->IomfbBringUpFailed = TRUE;
        return Platform->Dcpep.channel_dirty != 0
                   ? STATUS_IO_TIMEOUT
                   : STATUS_DEVICE_PROTOCOL_ERROR;
#else
        return STATUS_DEVICE_PROTOCOL_ERROR;
#endif
    }
    /* The client session now exists; D589 can be delivered to it.  Keep the
     * client active so ongoing callbacks (get_time, hotplug) still reach it. */
    Platform->IomfbClientOpen = TRUE;
    return STATUS_SUCCESS;
}

static VOID AppleDisplayIomfbClientTeardown(
    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform)
{
    if (Platform == NULL)
        return;
    Platform->IomfbClientActive = FALSE;
    Platform->IomfbClientOpen = FALSE;
#if AGXW_ENABLE_IOMFB_CLIENT
    Platform->IomfbBringUpFailed = FALSE;
#endif
    if (Platform->IomfbMappings != NULL) {
        /* Only safe after firmware quiesce; callers arrange that ordering. */
        asi_dcp_iomfb_client_reset(&Platform->Iomfb);
        ExFreePoolWithTag(Platform->IomfbMappings,
                          APPLE_DISPLAY_RTKIT_POOL_TAG);
        Platform->IomfbMappings = NULL;
    }
    Platform->IomfbMappingCapacity = 0;
    Platform->IomfbMappingCount = 0;
}

/*
 * The present-completion path. DCP raises these callbacks on endpoint 0x37
 * while the AP's own call is still outstanding, so this runs on the thread
 * inside asi_dcp_dcpep_runtime_call -- reentrancy the GPU interface contract
 * names explicitly.
 *
 * Returning non-zero declines a callback; the runtime acknowledges it anyway
 * with a zeroed reply so DCP is never left waiting on this driver.
 *
 * Routing: D589 (complete) and D592 (abort) are the swap tracker's, handled
 * here first.  Everything else, when the IOMFB client is active, is the
 * client's (the boot storm and its steady-state callbacks).  In the default
 * IBOOT mode the client is never active and only the two swap callbacks are
 * recognised, exactly as before this feature existed.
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
    /*
     * Everything else belongs to the IOMFB client when it is active: the
     * boot storm and its steady-state callbacks.  The client returns
     * ASI_DCP_IOMFB_OK when it handled the callback (write its reply into
     * the pre-zeroed Output), and ASI_DCP_IOMFB_UNHANDLED for a tag it does
     * not model -- which we decline, so the runtime still acks with zeros.
     */
    if (Platform->IomfbClientActive) {
        /* D593 enable_backlight_message_ap_gated: DCP's brightness state
         * desynchronizes across power changes; Asahi answers by marking
         * brightness dirty so the next swap re-carries it
         * (iomfb_template.c:497-510).  A408 is this driver's brightness
         * transport, so the same mark makes the next present republish the
         * cached DAC.  The client still counts and void-acks the callback. */
        if (RtlCompareMemory(Tag, "D593", 4) == 4) {
            Platform->BrightnessUpdatePending = TRUE;
        }
        return asi_dcp_iomfb_client_callback(&Platform->Iomfb, Tag, Input,
                                             InputLength, Output,
                                             OutputLength) ==
                       ASI_DCP_IOMFB_OK
                   ? 0
                   : -1;
    }
    UNREFERENCED_PARAMETER(Output);
    UNREFERENCED_PARAMETER(OutputLength);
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

    /* DcpepReady proves the transport; IomfbClientOpen proves there is a
     * client for DCP to complete the swap to.  Presenting over dcpep without
     * the latter is what produced submitted=N completed=0 on every build. */
    if (Platform->DcpepReady && Platform->IomfbClientOpen) {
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
        Config.surface_slot = ASI_DCPEP_SWAP_PRIMARY_SLOT;
        Config.clear_surfaces = !Platform->SurfacesCleared;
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
        /* The clear rode on a swap the firmware accepted; do not repeat it. */
        Platform->SurfacesCleared = TRUE;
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
    /*
     * The v3 iboot path retires by pipelined SET_SURFACE acknowledgement.
     *
     * This used to advertise quiesce-only retirement on the grounds that it
     * "has no D589". That conflated the completion with one particular
     * carrier: SET_SURFACE is a synchronous EPIC command whose reply is DCP
     * telling us it processed the surface change, which is precisely the fact
     * D589 would have conveyed. The dcpep D589 never arrives at all -- it is
     * delivered to the AP client session that first_client_open creates, and
     * we never bring up the IOMFB client (we drive the panel entirely through
     * the iboot endpoint 0x23), so DCP has no client to notify.
     */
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
    if (asi_disp_swap_accept(&Platform->Swap, SwapId) != ASI_DISP_SWAP_OK)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    AppleDisplayRtkitPlatformAcceptSurface(
        Platform, SurfaceToken, DeviceAddress, Stride, Width, Height);
    /* DCP has acknowledged the switch to this surface, so the one before it is
     * definitively no longer the scanout target.  Retire that one, never this
     * one -- see IbootSwapPipelined. */
    if (Platform->IbootSwapPipelined) {
        (void)asi_disp_swap_completed(
            &Platform->Swap, Platform->IbootPreviousSwapId,
            AppleDisplayNowNs(), NULL);
    }
    Platform->IbootPreviousSwapId = SwapId;
    Platform->IbootSwapPipelined = TRUE;
    return STATUS_SUCCESS;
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
    /* A retried boot must not inherit a prior attempt's client state; the
     * dcpep present path keys on IomfbClientOpen. */
    Platform->IomfbClientActive = FALSE;
    Platform->IomfbClientOpen = FALSE;
#if AGXW_ENABLE_IOMFB_CLIENT
    Platform->IomfbBringUpFailed = FALSE;
    Platform->IomfbOpenElapsedMs = 0;
#endif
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
    /*
     * IOMFB AP-client bring-up.  Asahi runs iomfb_start (the A401 chain)
     * immediately after InitComplete, before any modeset (iomfb.c:490-521);
     * we do the same, right after the dcpep transport is up and before the
     * iboot endpoint even starts.  It runs ONLY in IOMFB mode; the default
     * IBOOT boot skips it entirely.  Failure is non-fatal: DcpepReady stays
     * TRUE (the transport works), IomfbClientOpen stays FALSE, and the
     * present path falls back to the proven iboot SET_SURFACE route.
     */
    if (Platform->DcpepReady &&
        Platform->DcpClientMode == APPLE_DISPLAY_DCP_CLIENT_IOMFB) {
        NTSTATUS IomfbStatus = AppleDisplayIomfbClientBringUp(Platform);

        if (NT_SUCCESS(IomfbStatus)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplay: IOMFB client open (first_client_open "
                       "ok, main_display=%u); dcpep D589 path armed\n",
                       Platform->Iomfb.is_main_display);
        } else {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplay: IOMFB client bring-up failed "
                       "ntstatus=%08x step=%u open_status=%d boot1_step=%u; "
                       "keeping iboot completion path\n",
                       (ULONG)IomfbStatus, Platform->Iomfb.open_step,
                       Platform->Iomfb.open_status, Platform->Iomfb.boot1_step);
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
    /* Both present routes yield a completion now: dcpep D589 once the IOMFB
     * client exists, and otherwise the synchronous SET_SURFACE acknowledgement
     * on the iboot endpoint, which is available whenever takeover is active.
     * Which one is advertised is decided in QueryScanoutCapsV3. */
    asi_disp_swap_set_completion_source(&Platform->Swap, true);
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
    /* The boot-time A407 is skipped after a failed IOMFB bring-up: the
     * runtime may be refusing calls (channel_dirty) and failing THIS boot
     * over an optional dcpep transaction would demote the machine from a
     * working iboot panel to POST-only scanout. */
#if AGXW_ENABLE_IOMFB_CLIENT
    if (Platform->DcpepReady && !Platform->IomfbBringUpFailed) {
#else
    if (Platform->DcpepReady) {
#endif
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
    /*
     * Firmware is now proven stopped, so the DCP can no longer reference the
     * buffers the IOMFB boot storm mapped.  Unmap and free them while the DCP
     * DART is still attached (it is released later, in the DCP platform
     * release).  Teardown is a no-op unless IOMFB mode actually opened a
     * client, so a default IBOOT quiesce is unchanged.
     */
    AppleDisplayIomfbClientTeardown(Platform);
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
