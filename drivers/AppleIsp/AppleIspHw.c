/* SPDX-License-Identifier: MIT */
/*
 * The ISP coprocessor, driven: power domains, reset, the three-stage firmware
 * handshake, and the IPC ring runtime.
 *
 * Every constant, offset, magic number and ordering decision below comes from
 * AppleIspCore.h / AppleIspBootCore.h / AppleIspIpcCore.h, which are
 * host-tested.  This file contributes MMIO and waiting, and deliberately
 * contains no hardware facts of its own -- if a value looks like a hardware
 * fact and is spelled out here rather than named, that is a bug.
 *
 * Reimplemented from the GPL-2.0 Linux driver drivers/media/platform/apple/isp/
 * (isp-fw.c, isp-ipc.c) at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd.  See LICENSES.md.
 */

#include "AppleIsp.h"

static const char *const g_PhaseName[NtasiIspPhaseCount] = {
    "unstarted",
    "resources-mapped",
    "dart-adopted",
    "firmware-mapping-verified",
    "power-domains-up",
    "coproc-reset",
    "firmware-alive",
    "surfaces-mapped",
    "stage2-complete",
    "channels-resolved",
    "command-channel-live",
    "sensor-identified",
    "config-selected",
    "capture-configured",
    "streaming",
};

VOID AppleIspAdvancePhase(_Inout_ PNTASI_ISP_DEVICE Device,
                          _In_ NTASI_ISP_PHASE Phase)
{
    if ((ULONG)Phase >= (ULONG)NtasiIspPhaseCount)
        return;
    /* Phase only ever moves forward: it records the last thing that WORKED. */
    if ((ULONG)Phase <= Device->Telemetry.Phase)
        return;

    Device->Telemetry.Phase = (ULONG)Phase;
    NTASI_ISP_INFO("phase -> %s", g_PhaseName[Phase]);
}

VOID AppleIspRecordFailure(_Inout_ PNTASI_ISP_DEVICE Device, _In_ NTSTATUS Status)
{
    if (Device->Telemetry.FailureStatus == 0)
        Device->Telemetry.FailureStatus = Status;
}

VOID AppleIspDelayMs(_In_ ULONG Milliseconds)
{
    LARGE_INTEGER interval;

    /* Relative, in 100 ns units. */
    interval.QuadPart = -((LONGLONG)Milliseconds * 10000LL);
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* ------------------------------------------------------------ power domains */

static NTSTATUS AppleIspPmgrSet(_In_ PVOID Pmgr, _In_ ULONG Offset,
                                _In_ ULONG TargetState)
{
    ULONG value;
    ULONG tries;

    value = AppleIspRead32(Pmgr, Offset);
    value &= ~NTASI_ISP_PMGR_TARGET_PS_MASK;
    value |= TargetState & NTASI_ISP_PMGR_TARGET_PS_MASK;
    AppleIspWrite32(Pmgr, Offset, value);

    /* m1n1 src/pmgr.c polls ACTUAL_PS with a generous budget; 10 ms at 10 us. */
    for (tries = 0; tries < 1000u; tries++) {
        value = AppleIspRead32(Pmgr, Offset);
        if (((value & NTASI_ISP_PMGR_ACTUAL_PS_MASK) >>
             NTASI_ISP_PMGR_ACTUAL_PS_SHIFT) == TargetState)
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(10);
    }

    NTASI_ISP_ERR("pmgr_east+%04lx never reached ps %lu (reg=%08lx)", Offset,
                  TargetState, value);
    return STATUS_DEVICE_POWER_FAILURE;
}

NTSTATUS AppleIspPowerUp(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID pmgr = Device->Mapped[NTASI_ISP_RES_PMGR];
    NTSTATUS status;
    ULONG i;

    if (pmgr == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /*
     * ps_isp_sys first: it is the parent of everything else and the live ADT
     * shows it gated at boot (`on = False`), so the OS must raise it.  Then the
     * seven in device-tree order, which the live ADT's parent graph
     * independently proves is safe -- every domain's parent appears earlier in
     * the list than the domain itself, and AppleIspCoreTests asserts that.
     */
    status = AppleIspPmgrSet(pmgr, NTASI_ISP_PS_ISP_SYS, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(status))
        return status;

    for (i = 0; i < NTASI_ISP_PS_COUNT; i++) {
        status = AppleIspPmgrSet(pmgr, ntasi_isp_power_domain_order[i],
                                 NTASI_ISP_PMGR_PS_ACTIVE);
        if (!NT_SUCCESS(status))
            return status;
    }

    /*
     * The four ISPSENS gates the live ADT lists in isp0's `power-gates` are
     * deliberately NOT touched.  Asahi streams video on this exact machine
     * without them and CISP_CMD_SET_ISP_PMU_BASE exists precisely so the
     * firmware can gate its own sub-blocks.  See AppleIspCore.h.
     */

    AppleIspAdvancePhase(Device, NtasiIspPhasePowerDomainsUp);
    return STATUS_SUCCESS;
}

VOID AppleIspPowerDown(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID pmgr = Device->Mapped[NTASI_ISP_RES_PMGR];
    ULONG i;

    if (pmgr == NULL)
        return;

    /* Reverse order: a domain must not outlive its parent. */
    for (i = NTASI_ISP_PS_COUNT; i > 0u; i--) {
        (VOID)AppleIspPmgrSet(pmgr, ntasi_isp_power_domain_order[i - 1u],
                              NTASI_ISP_PMGR_PS_PWRGATE);
    }
    (VOID)AppleIspPmgrSet(pmgr, NTASI_ISP_PS_ISP_SYS,
                          NTASI_ISP_PMGR_PS_PWRGATE);
}

/* -------------------------------------------------------------- reset / run */

NTSTATUS AppleIspResetCoproc(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID coproc = Device->Mapped[NTASI_ISP_RES_COPROC];
    PVOID gpio = Device->Mapped[NTASI_ISP_RES_GPIO];
    ULONG tries;
    ULONG i;

    if (coproc == NULL || gpio == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    AppleIspWrite32(gpio, NTASI_ISP_GPIO_CLOCK_EN, 1u);

    AppleIspWrite32(coproc, NTASI_ISP_COPROC_EDPRCR,
                    NTASI_ISP_RESET_EDPRCR_VALUE);

    for (i = 0; i < NTASI_ISP_RESET_FABRIC_COUNT; i++) {
        AppleIspWrite32(coproc, ntasi_isp_reset_fabric_offsets[i],
                        NTASI_ISP_RESET_FABRIC_VALUE);
    }

    for (i = 0; i < NTASI_ISP_COPROC_IRQ_MASK_COUNT; i++) {
        AppleIspWrite32(coproc, ntasi_isp_irq_mask_offset(i),
                        NTASI_ISP_RESET_IRQ_MASK_VALUE);
    }

    /* Two undocumented status words that must drain to zero.  No delay in the
     * reference either -- these are a bounded spin, not a timed wait. */
    for (tries = 0; tries < NTASI_ISP_RESET_POLL_TRIES; tries++) {
        if (AppleIspRead32(coproc, NTASI_ISP_COPROC_POLL_A) == 0u)
            break;
    }
    if (tries == NTASI_ISP_RESET_POLL_TRIES) {
        NTASI_ISP_ERR("coproc+0x818 never drained");
        Device->Telemetry.FailedBootStep = NTASI_ISP_STEP_RESET_POLL_818;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    for (tries = 0; tries < NTASI_ISP_RESET_POLL_TRIES; tries++) {
        if (AppleIspRead32(coproc, NTASI_ISP_COPROC_POLL_B) == 0u)
            break;
    }
    if (tries == NTASI_ISP_RESET_POLL_TRIES) {
        NTASI_ISP_ERR("coproc+0x81c never drained");
        Device->Telemetry.FailedBootStep = NTASI_ISP_STEP_RESET_POLL_81C;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    /*
     * ntasi_isp_coproc_in_wfi() is a MASK test against 0x3, not an equality
     * test.  An earlier revision of AppleIspCore.h carried 0x4 here, which would
     * have waited forever for a bit the firmware never sets.
     */
    for (tries = 0; tries < NTASI_ISP_FIRMWARE_MAX_TRIES; tries++) {
        if (ntasi_isp_coproc_in_wfi(
                AppleIspRead32(coproc, NTASI_ISP_COPROC_STATUS)))
            break;
        AppleIspDelayMs(NTASI_ISP_FIRMWARE_MDELAY_MS);
    }
    if (tries == NTASI_ISP_FIRMWARE_MAX_TRIES) {
        NTASI_ISP_ERR("coproc never parked in WFI (status=%08lx)",
                      AppleIspRead32(coproc, NTASI_ISP_COPROC_STATUS));
        Device->Telemetry.FailedBootStep = NTASI_ISP_STEP_RESET_WAIT_WFI;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseCoprocReset);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspPollGpio(_Inout_ PNTASI_ISP_DEVICE Device,
                                 _In_ ULONG Index, _In_ ULONG Expected,
                                 _In_ ULONG Tries, _Out_opt_ PULONG Observed)
{
    PVOID gpio = Device->Mapped[NTASI_ISP_RES_GPIO];
    ULONG value = 0;
    ULONG i;

    for (i = 0; i < Tries; i++) {
        value = AppleIspRead32(gpio, ntasi_isp_gpio_offset(Index));
        if (value == Expected) {
            if (Observed != NULL)
                *Observed = value;
            return STATUS_SUCCESS;
        }
        AppleIspDelayMs(NTASI_ISP_FIRMWARE_MDELAY_MS);
    }

    if (Observed != NULL)
        *Observed = value;
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS AppleIspRunHandshake(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ enum ntasi_isp_handshake Which)
{
    const struct ntasi_isp_handshake_step *step =
        &ntasi_isp_handshake_steps[Which];
    PVOID gpio = Device->Mapped[NTASI_ISP_RES_GPIO];
    ULONG observed = 0;
    NTSTATUS status;

    if (step->write_valid) {
        AppleIspWrite32(gpio, ntasi_isp_gpio_offset(step->write_gpio),
                        step->write_value);
    }

    status = AppleIspPollGpio(Device, step->poll_gpio, step->poll_equals,
                              step->poll_tries, &observed);
    if (!NT_SUCCESS(status)) {
        NTASI_ISP_ERR("%s: gpio[%lu] stuck at %08lx, wanted %08lx", step->name,
                      step->poll_gpio, observed, step->poll_equals);
    }

    return status;
}

NTSTATUS AppleIspStage1(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID coproc = Device->Mapped[NTASI_ISP_RES_COPROC];
    PVOID gpio = Device->Mapped[NTASI_ISP_RES_GPIO];
    PVOID mbox = Device->Mapped[NTASI_ISP_RES_MBOX];
    NTSTATUS status;
    ULONG i;

    for (i = 0; i < NTASI_ISP_GPIO_COUNT; i++)
        AppleIspWrite32(gpio, ntasi_isp_gpio_offset(i), 0u);

    AppleIspWrite32(mbox, NTASI_ISP_MBOX_IRQ_ENABLE, 0u);

    AppleIspWrite32(coproc, NTASI_ISP_COPROC_CONTROL, 0u);
    AppleIspWrite32(coproc, NTASI_ISP_COPROC_CONTROL,
                    NTASI_ISP_COPROC_CONTROL_RUN);

    /*
     * ==================================================================
     * THE TOKEN
     * ==================================================================
     * gpio[7] transitioning to 0x8042006 is the firmware saying "my image is
     * intact and I am executing".  Combined with the DART walk already done in
     * AppleIspDartAdopt, reaching this line means the whole "does the ISP
     * firmware carveout survive the Windows boot chain" question is answered
     * yes, for the first time, on real hardware.
     */
    status = AppleIspRunHandshake(Device, NTASI_ISP_HANDSHAKE_STAGE1);
    if (!NT_SUCCESS(status)) {
        Device->Telemetry.FailedBootStep = NTASI_ISP_STEP_WAIT_MAGIC;
        return status;
    }

    Device->Telemetry.Stage1Magic =
        AppleIspRead32(gpio, ntasi_isp_gpio_offset(7));
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareAlive);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- stage 2 */

NTSTATUS AppleIspStage2(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID gpio = Device->Mapped[NTASI_ISP_RES_GPIO];
    struct ntasi_isp_bootargs_input args;
    ULONG channelCount;
    ULONG argsOffset;
    ULONG extraSize;
    bool expected = false;
    NTSTATUS status;

    channelCount = AppleIspRead32(
        gpio, ntasi_isp_gpio_offset(NTASI_ISP_GPIO_STAGE2_CHANNEL_COUNT));
    argsOffset = AppleIspRead32(
        gpio, ntasi_isp_gpio_offset(NTASI_ISP_GPIO_STAGE2_ARGS_OFFSET));
    extraSize = AppleIspRead32(
        gpio, ntasi_isp_gpio_offset(NTASI_ISP_GPIO_STAGE2_EXTRA_SIZE));

    Device->Telemetry.ChannelCount = channelCount;
    Device->Telemetry.ExtraHeapSize = extraSize;

    if (!ntasi_isp_stage2_channel_count_is_sane(channelCount, &expected)) {
        NTASI_ISP_ERR("firmware reported an unusable channel count %lu",
                      channelCount);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    Device->Telemetry.ChannelCountExpected = expected ? 1u : 0u;
    if (!expected) {
        NTASI_ISP_ERR("firmware reported %lu channels, every known machine "
                      "reports %u -- continuing", channelCount,
                      NTASI_ISP_IPC_EXPECTED_CHANNELS);
    }

    if (!ntasi_isp_stage2_extra_size_is_sane(extraSize)) {
        NTASI_ISP_ERR("firmware asked for an unusable extra heap of %lu bytes",
                      extraSize);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /*
     * The IPC and data surfaces are fixed-size and the extra heap is whatever
     * the firmware just asked for.  All three are mapped above heap_top; none
     * can collide with the firmware image, by construction and by the second
     * gate inside AppleIspDartMap.
     */
    status = AppleIspSurfaceCreate(Device, NTASI_ISP_FIRMWARE_IPC_SIZE,
                                   &Device->IpcSurface);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleIspSurfaceCreate(Device, NTASI_ISP_FIRMWARE_DATA_SIZE,
                                   &Device->DataSurface);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleIspSurfaceCreate(Device, extraSize, &Device->ExtraSurface);
    if (!NT_SUCCESS(status))
        return status;

    AppleIspAdvancePhase(Device, NtasiIspPhaseSurfacesMapped);

    if (!ntasi_isp_stage2_layout(Device->IpcSurface.Iova,
                                 Device->IpcSurface.Size, argsOffset,
                                 NTASI_ISP_CMD_MAX_SIZE, &Device->Layout)) {
        NTASI_ISP_ERR("firmware args_offset %lu does not fit the IPC surface",
                      argsOffset);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Device->CommandIova = Device->Layout.cmd_iova;
    Device->CommandBlock =
        (PUCHAR)Device->IpcSurface.Virtual + Device->Layout.cmd_offset_in_surface;

    RtlZeroMemory(&args, sizeof(args));
    args.ipc_iova = Device->IpcSurface.Iova;
    args.ipc_size = Device->IpcSurface.Size;
    args.heap_top = NTASI_ISP_DEFAULT_HEAP_TOP;
    args.extra_iova = Device->ExtraSurface.Iova;
    args.extra_size = Device->ExtraSurface.Size;
    args.args_iova = Device->Layout.args_iova;
    /* Platform id 7, not the 3 J414s would inherit from J314.  The builder
     * refuses anything else, so this cannot drift silently. */
    args.platform_id = NTASI_ISP_J414S_PLATFORM_ID;

    if (ntasi_isp_bootargs_build((PUCHAR)Device->IpcSurface.Virtual +
                                     Device->Layout.args_offset_in_surface,
                                 (size_t)(Device->IpcSurface.Size -
                                          Device->Layout.args_offset_in_surface),
                                 &args) != NTASI_ISP_BOOTARGS_SIZE) {
        NTASI_ISP_ERR("bootargs refused: ipc=%I64x extra=%I64x/%I64x",
                      args.ipc_iova, args.extra_iova, args.extra_size);
        return STATUS_INVALID_PARAMETER;
    }

    /* Publish where the block landed, then ring gpio[7]. */
    AppleIspWrite32(gpio,
                    ntasi_isp_gpio_offset(NTASI_ISP_GPIO_STAGE2_ARGS_IOVA_LO),
                    (ULONG)(Device->Layout.args_iova & 0xffffffffull));
    AppleIspWrite32(gpio,
                    ntasi_isp_gpio_offset(NTASI_ISP_GPIO_STAGE2_ARGS_IOVA_HI),
                    (ULONG)(Device->Layout.args_iova >> 32));

    status = AppleIspRunHandshake(Device, NTASI_ISP_HANDSHAKE_STAGE2);
    if (!NT_SUCCESS(status))
        return status;

    AppleIspAdvancePhase(Device, NtasiIspPhaseStage2Complete);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- stage 3 */

PUCHAR AppleIspRing(_In_ PNTASI_ISP_DEVICE Device,
                    _In_ const struct ntasi_isp_channel *Channel)
{
    return (PUCHAR)Device->IpcSurface.Virtual + Channel->offset;
}

NTSTATUS AppleIspStage3(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID gpio = Device->Mapped[NTASI_ISP_RES_GPIO];
    ULONGLONG tableIova;
    ULONGLONG tableOffset = 0;
    ULONG i;
    ULONG j;
    int parsed;
    NTSTATUS status;

    tableIova = (ULONGLONG)AppleIspRead32(
        gpio, ntasi_isp_gpio_offset(NTASI_ISP_GPIO_STAGE3_TABLE_IOVA_LO));
    tableIova |= ((ULONGLONG)AppleIspRead32(
                      gpio,
                      ntasi_isp_gpio_offset(NTASI_ISP_GPIO_STAGE3_TABLE_IOVA_HI)))
                 << 32;

    /*
     * The table address is firmware-supplied and points into memory the
     * firmware can write.  Bounds-check it against our own surface BEFORE
     * turning it into a pointer -- everything downstream of here dereferences
     * fields the firmware chose.
     */
    if (!ntasi_isp_ipc_translate(tableIova,
                                 (ULONGLONG)Device->Telemetry.ChannelCount *
                                     NTASI_ISP_CHAN_DESC_SIZE,
                                 Device->IpcSurface.Iova,
                                 Device->IpcSurface.Size, &tableOffset)) {
        NTASI_ISP_ERR("channel table at %I64x is outside the IPC surface",
                      tableIova);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    parsed = ntasi_isp_channel_table_parse(
        (const uint8_t *)Device->IpcSurface.Virtual + tableOffset,
        (size_t)(Device->IpcSurface.Size - tableOffset),
        Device->Telemetry.ChannelCount, Device->IpcSurface.Iova,
        Device->IpcSurface.Size, &Device->Channels);
    if (parsed != NTASI_ISP_IPC_OK) {
        NTASI_ISP_ERR("channel table rejected (%d)", parsed);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    /*
     * Pre-ACK every slot of every COMMAND ring.  The firmware treats a slot
     * whose arg0 lacks the ACK bit as "the host has something for me", so a
     * freshly allocated (zeroed) ring would look like a full queue of empty
     * commands.
     */
    for (i = 0; i < Device->Channels.count; i++) {
        struct ntasi_isp_channel *chan = &Device->Channels.channels[i];
        PUCHAR ring = AppleIspRing(Device, chan);

        if (chan->type != NTASI_ISP_IPC_CHAN_TYPE_COMMAND)
            continue;

        for (j = 0; j < chan->num; j++) {
            ntasi_isp_message_encode_arg0(
                ring + ntasi_isp_channel_message_offset(chan, j),
                NTASI_ISP_IPC_FLAG_ACK);
        }
    }

    KeMemoryBarrier();

    status = AppleIspRunHandshake(Device, NTASI_ISP_HANDSHAKE_STAGE3);
    if (!NT_SUCCESS(status))
        return status;

    AppleIspAdvancePhase(Device, NtasiIspPhaseChannelsResolved);
    NTASI_ISP_INFO("%lu IPC channels resolved", Device->Channels.count);
    return STATUS_SUCCESS;
}

VOID AppleIspShutdownFirmware(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID coproc = Device->Mapped[NTASI_ISP_RES_COPROC];

    if (Device->Telemetry.Phase < (ULONG)NtasiIspPhaseFirmwareAlive)
        return;

    if (Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive) {
        if (ntasi_isp_cmd_suspend(Device->CommandBlock,
                                  (size_t)Device->Layout.cmd_space) != 0u) {
            (VOID)AppleIspCommandSend(Device, NTASI_ISP_CMD_SIZE_SUSPEND, 0u);
        }
    }

    /*
     * The shutdown handshake writes into gpio[0], not gpio[7].  Getting that
     * index wrong leaves the firmware running while the host tears its surfaces
     * down underneath it -- which is a coprocessor DMAing into freed pool.
     */
    (VOID)AppleIspRunHandshake(Device, NTASI_ISP_HANDSHAKE_SHUTDOWN);

    if (coproc != NULL)
        AppleIspWrite32(coproc, NTASI_ISP_COPROC_CONTROL, 0u);
}

/* ------------------------------------------------------------ IPC runtime */

VOID AppleIspRingDoorbell(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ const struct ntasi_isp_channel *Channel)
{
    PVOID mbox2 = Device->Mapped[NTASI_ISP_RES_MBOX2];

    KeMemoryBarrier();
    AppleIspWrite32(mbox2, NTASI_ISP_MBOX2_IRQ_DOORBELL, Channel->doorbell);
}

VOID AppleIspReadMessage(_In_ PNTASI_ISP_DEVICE Device,
                         _In_ const struct ntasi_isp_channel *Channel,
                         _In_ ULONG Index,
                         _Out_ struct ntasi_isp_message *Message)
{
    ntasi_isp_message_decode(AppleIspRing(Device, Channel) +
                                 ntasi_isp_channel_message_offset(Channel, Index),
                             Message);
}

VOID AppleIspWriteMessage(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ const struct ntasi_isp_channel *Channel,
                          _In_ ULONG Index,
                          _In_ const struct ntasi_isp_message *Message)
{
    PUCHAR slot = AppleIspRing(Device, Channel) +
                  ntasi_isp_channel_message_offset(Channel, Index);

    /*
     * Tail first, arg0 last, and a barrier between.  arg0 is what marks the
     * slot valid to the firmware; writing it before args 1..7 is a live race
     * that this driver would lose on a machine with eight performance cores.
     */
    ntasi_isp_message_encode_tail(slot, Message);
    KeMemoryBarrier();
    ntasi_isp_message_encode_arg0(slot, Message->arg[0]);
    KeMemoryBarrier();
}

/*
 * SHAREDMALLOC: the firmware asks the host for memory at runtime.
 *
 * A free request is deliberately IGNORED and merely acknowledged.  The
 * reference driver does the same and says why: "the fw continues to access the
 * surface after".  Honouring a free here is a use-after-free with a DMA engine
 * on the far side of it.
 */
static VOID AppleIspHandleSharedMalloc(_Inout_ PNTASI_ISP_DEVICE Device,
                                       _In_ const struct ntasi_isp_message *Request,
                                       _Out_ struct ntasi_isp_message *Reply)
{
    struct ntasi_isp_sm_request classified;
    NTASI_ISP_SURFACE surface;
    NTSTATUS status;

    ntasi_isp_sm_classify(Request, &classified);

    if (classified.action != NTASI_ISP_SM_ACTION_ALLOCATE) {
        ntasi_isp_sm_reply_ack(Reply, Request->arg[0]);
        return;
    }

    if (classified.size == 0u || classified.size > NTASI_ISP_SM_MAX_ALLOC) {
        NTASI_ISP_ERR("firmware asked for %I64u bytes; refusing",
                      classified.size);
        ntasi_isp_sm_reply_ack(Reply, Request->arg[0]);
        return;
    }

    /*
     * Refuse once the table is full rather than allocating a surface whose
     * address we would then have to throw away.  An unremembered surface is
     * both a leak until reboot and, if it happened to be the return surface,
     * a frame loop that can never read its own buffer list.
     */
    if (Device->SharedSurfaceCount >= NTASI_ISP_SHARED_SURFACES_MAX) {
        NTASI_ISP_ERR("firmware asked for a %u'th shared surface; refusing",
                      NTASI_ISP_SHARED_SURFACES_MAX + 1u);
        ntasi_isp_sm_reply_ack(Reply, Request->arg[0]);
        return;
    }

    status = AppleIspSurfaceCreate(Device, classified.size, &surface);
    if (!NT_SUCCESS(status)) {
        NTASI_ISP_ERR("SHAREDMALLOC of %I64u bytes failed (0x%08lx)",
                      classified.size, status);
        ntasi_isp_sm_reply_ack(Reply, Request->arg[0]);
        return;
    }

    /*
     * Held for the lifetime of the boot, not freed on request: the reference
     * ignores the firmware's free messages because "the fw continues to access
     * the surface after", and so do we.  Teardown reclaims the whole table at
     * the one point the coprocessor is known to be stopped.
     */
    Device->SharedSurface[Device->SharedSurfaceCount++] = surface;

    ntasi_isp_sm_reply_allocated(Reply, surface.Iova);
    NTASI_ISP_INFO("SHAREDMALLOC type=%08lx size=%I64u -> iova %I64x%s",
                   classified.surface_type, classified.size, surface.Iova,
                   classified.is_buffer_return ? " (buffer-return surface)" : "");
}

VOID AppleIspServiceChannels(_Inout_ PNTASI_ISP_DEVICE Device)
{
    ULONG i;

    PAGED_CODE();

    /*
     * CommandLock, not a lock of this function's own.  The channel cursors and
     * the shared command area are the same state AppleIspCommandSend mutates,
     * and that function calls this one from inside its own acquisition -- a
     * KMUTEX is recursive, so the nested acquire is free and a second lock
     * would only be a second way to deadlock.
     */
    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode,
                                FALSE, NULL);

    for (i = 0; i < Device->Channels.count; i++) {
        struct ntasi_isp_channel *chan = &Device->Channels.channels[i];
        struct ntasi_isp_message request;
        struct ntasi_isp_message reply;
        ULONG guard;

        if (chan->type != NTASI_ISP_IPC_CHAN_TYPE_REPORT)
            continue;

        /* Bounded: a firmware that never stops producing must not livelock the
         * work item that is draining it. */
        for (guard = 0; guard < chan->num; guard++) {
            AppleIspReadMessage(Device, chan, chan->cursor, &request);
            if (ntasi_isp_message_rx_done(request.arg[0]))
                break;

            RtlZeroMemory(&reply, sizeof(reply));

            switch (chan->role) {
            case NTASI_ISP_CHAN_TERMINAL:
                ntasi_isp_tm_reply(&reply);
                break;
            case NTASI_ISP_CHAN_SHAREDMALLOC:
                AppleIspHandleSharedMalloc(Device, &request, &reply);
                break;
            case NTASI_ISP_CHAN_BUF_T2H:
                /*
                 * The one channel whose acknowledgement carries a payload flag
                 * (ISP_IPC_BUFEXC_FLAG_ACK).  A bare ACK here is accepted by
                 * the ring and ignored by the firmware, which then stops
                 * returning buffers -- so this case must not fall through to
                 * the default below.
                 */
                AppleIspStreamHandleReturn(Device, &request, &reply);
                break;
            default:
                /* DEBUG and IO_T2H: a bare ACK is the whole protocol. */
                ntasi_isp_sm_reply_ack(&reply, request.arg[0]);
                break;
            }

            AppleIspWriteMessage(Device, chan, chan->cursor, &reply);
            AppleIspRingDoorbell(Device, chan);
            chan->cursor = ntasi_isp_channel_next_cursor(chan->cursor, chan->num);
        }
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspCommandSend(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONG InSize,
                             _In_ ULONG OutSize)
{
    const struct ntasi_isp_channel *chan =
        ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO);
    struct ntasi_isp_message request;
    struct ntasi_isp_message response;
    struct ntasi_isp_channel *mutable;
    ULONG slot;
    ULONG waited;
    NTSTATUS status = STATUS_IO_TIMEOUT;

    PAGED_CODE();

    if (chan == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (InSize == 0u || InSize > Device->Layout.cmd_space)
        return STATUS_INVALID_PARAMETER;
    if (OutSize > Device->Layout.cmd_space)
        return STATUS_INVALID_PARAMETER;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode,
                                FALSE, NULL);

    mutable = &Device->Channels.channels[
        Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
    slot = mutable->cursor;

    ntasi_isp_cisp_request(&request, Device->CommandIova, InSize, OutSize);
    AppleIspWriteMessage(Device, mutable, slot, &request);
    AppleIspRingDoorbell(Device, mutable);

    /*
     * Polled, not interrupt-driven, and that is deliberate.  The AIC line is
     * legal on this device (569 is below the GIC carrier's 1019 limit) but it
     * has never been observed to fire on Windows, and a bring-up path that
     * cannot complete without an untested interrupt cannot measure anything.
     * The interrupt is still connected -- it just makes this loop finish sooner
     * rather than being the only way it finishes.
     */
    for (waited = 0; waited < NTASI_ISP_CISP_TIMEOUT_MS; waited++) {
        AppleIspReadMessage(Device, mutable, slot, &response);
        if (ntasi_isp_message_tx_acked(request.arg[0], response.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }

        AppleIspServiceChannels(Device);
        AppleIspDelayMs(1);
    }

    if (NT_SUCCESS(status)) {
        mutable->cursor = ntasi_isp_channel_next_cursor(mutable->cursor,
                                                        mutable->num);
    } else {
        Device->Telemetry.CommandTimeouts++;
        NTASI_ISP_ERR("CISP command timed out after %u ms (in=%lu out=%lu)",
                      NTASI_ISP_CISP_TIMEOUT_MS, InSize, OutSize);
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}
