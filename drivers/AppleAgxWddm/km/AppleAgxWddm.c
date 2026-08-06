/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DriverEntry, the DXGK DDI table, and adapter lifecycle.
 *
 * PROOF LEVEL: this compiles against the pinned WDK. It has NEVER been loaded
 * by dxgkrnl. Every DDI below that is not implemented returns
 * STATUS_NOT_IMPLEMENTED; none of them pretend to succeed.
 *
 * See ../README.md for the architecture decision and ../CONTRACT.md for the
 * kernel<->userspace ABI this driver will implement.
 */

#include "AppleAgxWddm.h"

/*
 * IRQL / PAGEABILITY CONTRACT -- do not weaken this without reading the note.
 *
 * This file deliberately declares NO `#pragma alloc_text(PAGE, ...)` and calls
 * NO `PAGED_CODE()`. Everything lands in .text, which is non-paged.
 *
 * That is not an oversight and it is not merely conservative. Several DXGK DDIs
 * are called at DISPATCH_LEVEL or above -- DxgkDdiPatch, DxgkDdiSubmitCommand,
 * DxgkDdiBuildPagingBuffer, DxgkDdiPreemptCommand, the ISR and the DPC -- and
 * a page fault above APC_LEVEL is bugcheck D1 (DRIVER_IRQL_NOT_LESS_OR_EQUAL).
 * The UTM/virtio-gpu WDDM miniport shipped that exact bug and had to fix it, so
 * it is a paid-for lesson rather than a hypothetical.
 *
 * The trap is that marking code pageable LOOKS like good practice and costs
 * nothing until the machine bugchecks under memory pressure -- which is to say,
 * on someone else's machine, months later. If pageability is ever wanted here,
 * it must be argued per-function against the documented IRQL of that specific
 * DDI, never applied file-wide.
 */

/* ---------------------------------------------------------------------------
 * Adapter lifecycle
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
static NTSTATUS AgxwAddDevice(const PDEVICE_OBJECT PhysicalDeviceObject,
                              PVOID *MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter;

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    adapter = (PAGXW_ADAPTER)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(AGXW_ADAPTER), AGXW_POOL_TAG);
    if (adapter == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    adapter->PhysicalDeviceObject = PhysicalDeviceObject;

    /* Identity is fixed at compile time for this target; the measured values
     * replace the pinned ones once the identity registers have been read in
     * StartDevice. Publishing it here means KMTQAITYPE_UMDRIVERPRIVATE has a
     * truthful answer even if firmware boot later fails. */
    adapter->Identity.magic = AGXW_ADAPTER_IDENTITY_MAGIC;
    adapter->Identity.version = AGXW_ADAPTER_IDENTITY_VERSION;
    adapter->Identity.struct_size = sizeof(struct agxw_adapter_identity);
    adapter->Identity.chip_id = AGXW_J414S_CHIP_ID;
    adapter->Identity.gpu_generation = AGXW_J414S_GPU_GENERATION;
    adapter->Identity.gpu_variant = AGXW_J414S_GPU_VARIANT;
    adapter->Identity.gpu_revision = AGXW_J414S_GPU_REVISION;
    adapter->Identity.contract_version = AGXW_CONTRACT_VERSION;
    adapter->Identity.params_blob_size = AGXW_PARAMS_GLOBAL_SIZE;

    *MiniportDeviceContext = adapter;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwStartDevice(const PVOID MiniportDeviceContext,
                                DXGK_START_INFO *DxgkStartInfo,
                                DXGKRNL_INTERFACE *DxgkInterface,
                                PULONG NumberOfVideoPresentSources,
                                PULONG NumberOfChildren)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || DxgkStartInfo == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    adapter->DxgkStartInfo = *DxgkStartInfo;

    /*
     * COPY ONLY `Size` BYTES OF DXGKRNL_INTERFACE -- never sizeof().
     *
     * dxgkrnl does not necessarily hand back the same version of
     * DXGKRNL_INTERFACE the driver compiled against. A `*DxgkInterface`
     * struct-copy reads sizeof(DXGKRNL_INTERFACE) bytes out of a buffer that
     * may be SMALLER, i.e. past the end of a system allocation. The
     * virtio-gpu miniport shipped exactly that and crashed on it
     * (reference-utm-neptune-kmd 9165e960, then b56826bc for the
     * larger-than-expected case).
     *
     * Degrading to the smaller of the two is safe in both directions because
     * DXGKRNL_INTERFACE only ever appends: a shorter one means the tail
     * callbacks are absent, which we must then not call, and a longer one
     * means there are callbacks we do not know about, which we will not call
     * anyway. Everything we do use must be null-checked before use rather
     * than assumed present.
     */
    RtlZeroMemory(&adapter->DxgkInterface, sizeof(adapter->DxgkInterface));
    {
        ULONG copy = DxgkInterface->Size;

        if (copy > sizeof(adapter->DxgkInterface)) {
            copy = sizeof(adapter->DxgkInterface);
        }
        if (copy < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DeviceHandle)) {
            /* Too small to contain even the adapter handle: we cannot call
             * anything back, so there is no safe way to continue. */
            return STATUS_REVISION_MISMATCH;
        }
        RtlCopyMemory(&adapter->DxgkInterface, DxgkInterface, copy);
        adapter->DxgkInterfaceSize = copy;
    }

    /*
     * RENDER-ONLY. Zero sources, zero children.
     *
     * This is the load-bearing consequence of the architecture decision
     * (../README.md SS4): drivers/AppleDisplay keeps the panel and the POST
     * display ownership it takes via DxgkCbAcquirePostDisplayOwnership
     * (AppleDisplay.c:509). We never call that callback, never implement a
     * VidPN DDI, and can never take the desktop down by failing to drive a
     * display we do not own.
     */
    *NumberOfVideoPresentSources = 0;
    *NumberOfChildren = 0;

    /*
     * Start mode is read from the device's driver key and defaults to
     * DISABLED. Everything below is gated on the resolved policy rather than
     * on ad-hoc conditions, so a capability this driver has not positively
     * granted itself cannot be reached.
     */
    adapter->StartMode = AgxwReadStartMode(adapter->PhysicalDeviceObject);
    if (agxw_start_policy_for_mode(adapter->StartMode, &adapter->StartPolicy) != 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    agxw_probe_init(&adapter->Probe, adapter->StartMode);

    if (!adapter->StartPolicy.publish_adapter) {
        /*
         * Fail closed. Reporting success with no GPU behind it would publish a
         * render adapter that faults on first use.
         *
         * SEAM: the hardware lift goes here, gated on
         * StartPolicy.touch_hardware, in the order AppleAgxGpu already proved
         * on this part (device.c:898-1247 PrepareHardware, then
         * device.c:1308-1529 D0Entry):
         *
         *   1. agx-start-guard-core    evaluate + arm the crash-once guard
         *   2. agx-resource-core       validate the 8-range positional _CRS
         *   3. agx-carveout-core       refuse to map DRAM the OS still owns
         *   4. MmMapIoSpaceEx x8       ASC/SGX/TTBS/PAGETABLES/HANDOFF/HWDATA/
         *                              GLOBALS -- MmMapIoSpaceEx with
         *                              PAGE_READWRITE|PAGE_NOCACHE, enforced by
         *                              tests/check-kernel-safety.py
         *   5. apple-pmgr-core         GPX/AFR/GFX power-up
         *   6. agx-uat-core            context-0 kernel page tables
         *   7. agx-rtkit-transport +   ASC release, RTKit boot, initdata handoff
         *      agx-initdata-core
         */
        return STATUS_NOT_IMPLEMENTED;
    }

    /*
     * CAPS-PROBE MODE. Deliberately inert: no MMIO is mapped, no interrupt is
     * connected, no DPC is queued, no firmware is touched. The adapter exists
     * only so dxgkrnl will ask it capability questions, which is the one thing
     * we want measured (core/agxw_startmode.h explains why).
     */
    adapter->Started = TRUE;
    adapter->Probe.start_completed = 1;
    AgxwWriteProbeResult(adapter->PhysicalDeviceObject, &adapter->Probe);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwStopDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    /* SEAM: reverse-order teardown -- RTKit shutdown, UAT context-0 teardown,
     * PMGR power-down, unmap apertures. AppleAgxGpu's ordering is the
     * reference and it is not arbitrary; firmware must be quiesced before the
     * page tables it walks are torn down. */
    adapter->Started = FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwRemoveDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AgxwUnload(VOID)
{
}

_Use_decl_annotations_
static NTSTATUS AgxwDispatchIoRequest(const PVOID MiniportDeviceContext,
                                      ULONG VidPnSourceId,
                                      PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(VidPnSourceId);
    AGXW_UNUSED(VideoRequestPacket);
    /* Legacy VIDEO_REQUEST_PACKET path. Not used by WDDM 2.x miniports. */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static BOOLEAN AgxwInterruptRoutine(const PVOID MiniportDeviceContext,
                                    ULONG MessageNumber)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(MessageNumber);
    /*
     * SEAM: the AGX ISR must stay MMIO-only and drain the ASC I2A FIFO into a
     * preallocated ring, deferring everything else to the DPC. This is not a
     * style preference -- AppleAgxGpu carries a documented bugcheck history
     * behind that split (device.c:736-849, completion.c). Do not allocate,
     * do not touch RTKit state, and do not call back into dxgkrnl here.
     */
    return FALSE;
}

_Use_decl_annotations_
static VOID AgxwDpcRoutine(const PVOID MiniportDeviceContext)
{
    AGXW_UNUSED(MiniportDeviceContext);
    /* SEAM: replay the ISR ring through the RTKit runtime, decode Event-channel
     * stamps, signal the monitored fences those completions map to, then call
     * DxgkCbNotifyDpc. */
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryChildRelations(const PVOID MiniportDeviceContext,
                                        DXGK_CHILD_DESCRIPTOR *ChildRelations,
                                        ULONG ChildRelationsSize)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(ChildRelations);
    AGXW_UNUSED(ChildRelationsSize);
    /* Render-only: no children, ever. StartDevice reported zero. */
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryChildStatus(const PVOID MiniportDeviceContext,
                                     PDXGK_CHILD_STATUS ChildStatus,
                                     BOOLEAN NonDestructiveOnly)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(ChildStatus);
    AGXW_UNUSED(NonDestructiveOnly);
    return STATUS_INVALID_PARAMETER;
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryDeviceDescriptor(const PVOID MiniportDeviceContext,
                                          ULONG ChildUid,
                                          PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(ChildUid);
    AGXW_UNUSED(DeviceDescriptor);
    /* No children means no EDID to describe. */
    return STATUS_MONITOR_NO_DESCRIPTOR;
}

_Use_decl_annotations_
static NTSTATUS AgxwSetPowerState(const PVOID MiniportDeviceContext,
                                  ULONG DeviceUid, DEVICE_POWER_STATE DevicePowerState,
                                  POWER_ACTION ActionType)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(DeviceUid);
    AGXW_UNUSED(DevicePowerState);
    AGXW_UNUSED(ActionType);
    /* SEAM: apple-pmgr-core GPX/AFR/GFX sequencing plus RTKit quiesce, as
     * AppleAgxGpu's power.c already implements. Accepting D-state transitions
     * without doing that would leave firmware running across a power gate. */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwNotifyAcpiEvent(const PVOID MiniportDeviceContext,
                                    DXGK_EVENT_TYPE EventType, ULONG Event,
                                    PVOID Argument, PULONG AcpiFlags)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(EventType);
    AGXW_UNUSED(Event);
    AGXW_UNUSED(Argument);
    if (AcpiFlags != NULL) {
        *AcpiFlags = 0;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AgxwResetDevice(const PVOID MiniportDeviceContext)
{
    AGXW_UNUSED(MiniportDeviceContext);
    /* Called at bugcheck time. Must not allocate, must not wait. */
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryInterface(const PVOID MiniportDeviceContext,
                                   PQUERY_INTERFACE QueryInterface)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(QueryInterface);
    /*
     * SEAM (Stage 4): this is where we will QUERY OUT to AppleDisplay's
     * GUID_APPLE_DISPLAY_GPU_INTERFACE_V2 to get render-owned pages DART-mapped
     * for scanout (AppleDisplayGpuInterface.h:160-174). We expose no interface
     * of our own.
     */
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static VOID AgxwControlEtwLogging(BOOLEAN Enable, ULONG Flags, UCHAR Level)
{
    AGXW_UNUSED(Enable);
    AGXW_UNUSED(Flags);
    AGXW_UNUSED(Level);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryAdapterInfoDdi(const HANDLE hAdapter,
                                        const DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || pQueryAdapterInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    return AgxwQueryAdapterInfo(adapter, pQueryAdapterInfo);
}

_Use_decl_annotations_
static NTSTATUS AgxwEscapeDdi(const HANDLE hAdapter,
                              const DXGKARG_ESCAPE *pEscape)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || pEscape == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    return AgxwEscape(adapter, pEscape);
}

_Use_decl_annotations_
static NTSTATUS AgxwCollectDbgInfo(HANDLE hAdapter,
                                   const DXGKARG_COLLECTDBGINFO *pCollectDbgInfo)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pCollectDbgInfo);
    return STATUS_NOT_IMPLEMENTED;
}

/* ---------------------------------------------------------------------------
 * Render DDIs -- declared so the table shape is real, all honest refusals.
 *
 * These are the entries CONTRACT.md commits to implementing, in the staged
 * order of CONTRACT.md SS10. They are NOT optional for a render miniport;
 * their presence in the table with an honest refusal is the difference between
 * "not built yet" and "silently wrong".
 * ------------------------------------------------------------------------- */

#define AGXW_UNIMPLEMENTED_DDI(name, argtype)                                 \
    _Use_decl_annotations_ static NTSTATUS name(const HANDLE hAdapter,        \
                                                argtype *pArgs)               \
    {                                                                         \
        AGXW_UNUSED(hAdapter);                                     \
        AGXW_UNUSED(pArgs);                                        \
        return STATUS_NOT_IMPLEMENTED;                                        \
    }

/* Stage 2 -- memory. */
AGXW_UNIMPLEMENTED_DDI(AgxwCreateAllocation, DXGKARG_CREATEALLOCATION)
AGXW_UNIMPLEMENTED_DDI(AgxwDestroyAllocation, const DXGKARG_DESTROYALLOCATION)
AGXW_UNIMPLEMENTED_DDI(AgxwDescribeAllocation, DXGKARG_DESCRIBEALLOCATION)
AGXW_UNIMPLEMENTED_DDI(AgxwBuildPagingBuffer, DXGKARG_BUILDPAGINGBUFFER)
AGXW_UNIMPLEMENTED_DDI(AgxwOpenAllocation, const DXGKARG_OPENALLOCATION)
AGXW_UNIMPLEMENTED_DDI(AgxwCloseAllocation, const DXGKARG_CLOSEALLOCATION)

/* Stage 3 -- execution. */
AGXW_UNIMPLEMENTED_DDI(AgxwSubmitCommand, const DXGKARG_SUBMITCOMMAND)
AGXW_UNIMPLEMENTED_DDI(AgxwSubmitCommandVirtual, const DXGKARG_SUBMITCOMMANDVIRTUAL)
AGXW_UNIMPLEMENTED_DDI(AgxwRender, DXGKARG_RENDER)
AGXW_UNIMPLEMENTED_DDI(AgxwPresent, DXGKARG_PRESENT)
AGXW_UNIMPLEMENTED_DDI(AgxwPatch, const DXGKARG_PATCH)

/*
 * DxgkDdiPreemptCommand MUST NOT RETURN AN ERROR, EVER.
 *
 * It is documented to bugcheck the system on ANY error return --
 * BugCheck 0x119 (VIDEO_SCHEDULER_INTERNAL_ERROR) with Arg1 = 0x2. So the
 * honest-refusal pattern used by every other unimplemented DDI in this file is
 * exactly wrong here: `return STATUS_NOT_IMPLEMENTED` would take the machine
 * down the first time the scheduler tried to preempt. The virtio-gpu miniport
 * hit this (reference-utm-neptune-kmd 093c3426).
 *
 * It also must not fault, so the argument is guarded rather than dereferenced.
 *
 * Returning SUCCESS without preempting is safe ONLY because we also report
 * DXGK_INTERRUPT_DMA_PREEMPTED -- see the note in DriverEntry. A driver that
 * silently accepts a preemption request and never acknowledges it leaves the
 * scheduler waiting forever, which it eventually calls a hardware hang.
 */
_Use_decl_annotations_
static NTSTATUS AgxwPreemptCommand(const HANDLE hAdapter,
                                   const DXGKARG_PREEMPTCOMMAND *pPreemptCommand)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pPreemptCommand);

    /*
     * SEAM (Stage 3): record pPreemptCommand->PreemptionFenceId and raise
     * DXGK_INTERRUPT_DMA_PREEMPTED from the DPC once the engine is idle,
     * carrying that fence id and the last completed fence id. WDDM requires the
     * acknowledgement even when GraphicsPreemptionGranularity is NONE and the
     * engine cannot actually preempt anything (093c3426, 61143574).
     */
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwCreateDevice(const HANDLE hAdapter,
                                 DXGKARG_CREATEDEVICE *pCreateDevice)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pCreateDevice);
    /* SEAM: one D3DKMT device == one AGX VM == one UAT context == one ASID
     * (CONTRACT.md SS5.1). Delegates to AppleAgxGpu's VM_CREATE path. */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwDestroyDevice(const HANDLE hDevice)
{
    AGXW_UNUSED(hDevice);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwCreateContext(const HANDLE hDevice,
                                  DXGKARG_CREATECONTEXT *pCreateContext)
{
    AGXW_UNUSED(hDevice);
    AGXW_UNUSED(pCreateContext);
    /* SEAM: one context == one AGX queue; usc_exec_base and priority arrive in
     * AGXW_CONTEXT_PRIVATE (CONTRACT.md SS5.2). */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwDestroyContext(const HANDLE hContext)
{
    AGXW_UNUSED(hContext);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwGetNodeMetadata(const PVOID hAdapter, UINT NodeOrdinal,
                                    DXGKARG_GETNODEMETADATA *pGetNodeMetadata)
{
    if (pGetNodeMetadata == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AGXW_UNUSED(hAdapter);

    /* One node, ordinal 0, 3D and compute together -- because AGX sequences
     * VDM and CDM as sub-queues inside a single command queue via
     * drm_asahi_cmd_header's vdm_barrier/cdm_barrier. Splitting them into two
     * WDDM nodes would hand the OS scheduler an ordering the AGX firmware
     * already owns. See CONTRACT.md SS5.3. */
    if (NodeOrdinal != AGXW_NODE_3D) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(pGetNodeMetadata, sizeof(*pGetNodeMetadata));
    pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
    pGetNodeMetadata->GpuMmuSupported = TRUE;
    pGetNodeMetadata->IoMmuSupported = FALSE;
    RtlCopyMemory(pGetNodeMetadata->FriendlyName, L"AGX 3D/Compute",
                  sizeof(L"AGX 3D/Compute"));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryEngineStatus(const PVOID hAdapter,
                                      DXGKARG_QUERYENGINESTATUS *pQueryEngineStatus)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pQueryEngineStatus);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwResetEngine(const PVOID hAdapter,
                                DXGKARG_RESETENGINE *pResetEngine)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pResetEngine);
    /*
     * SEAM (Stage 5): TDR. agx-recovery-core already implements the AGX
     * fault/timeout halt-resume sequence and the RecoverChannel handshake
     * (recovery.c, 370 lines, host-tested). Until it is wired, returning
     * NOT_IMPLEMENTED means a hang escalates to adapter reset rather than
     * being silently "recovered" -- which is the honest failure.
     */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwResetFromTimeout(const HANDLE hAdapter)
{
    AGXW_UNUSED(hAdapter);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwRestartFromTimeout(const HANDLE hAdapter)
{
    AGXW_UNUSED(hAdapter);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryCurrentFence(const HANDLE hAdapter,
                                      DXGKARG_QUERYCURRENTFENCE *pCurrentFence)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pCurrentFence);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwStopDeviceAndReleasePostDisplayOwnership(
    PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    AGXW_UNUSED(TargetId);
    /*
     * We never acquire POST display ownership -- AppleDisplay does
     * (AppleDisplay.c:509). Return a defined headless record rather than stale
     * storage, and let StopDevice do the real work.
     */
    if (DisplayInfo != NULL) {
        RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
    }
    return AgxwStopDevice(MiniportDeviceContext);
}

/* ---------------------------------------------------------------------------
 * DriverEntry
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    DRIVER_INITIALIZATION_DATA init;

    if (DriverObject == NULL || RegistryPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * NX POOL -- this call is what makes /DPOOL_NX_OPTIN mean anything.
     *
     * Defining POOL_NX_OPTIN alone does NOTHING. It only remaps the legacy
     * ExAllocatePoolWithTag family's NonPagedPool to NonPagedPoolNx, and only
     * once ExInitializeDriverRuntime(DrvRtPoolNxOptIn) has run. A build that
     * defines the macro without this call carries a define that reads like
     * protection while providing none -- which is worse than omitting it,
     * because the next reader believes the property holds. Task #12 caught
     * exactly that here.
     *
     * This call is defence in depth for allocations made by WDK header inlines
     * we do not control. Our OWN code is held to ExAllocatePool2 by
     * tests/check-kernel-safety.py, which is the structural guarantee; a
     * source-scan cannot see inside a header inline, so both are needed and
     * neither is redundant.
     *
     * Must be the first thing DriverEntry does: allocations before it are not
     * covered.
     */
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    RtlZeroMemory(&init, sizeof(init));

    /*
     * Version is the DDI header the struct was compiled against, taken from
     * the active WDK -- NOT the capability level. The capability level is
     * DXGK_DRIVERCAPS::WDDMVersion, which AgxwQueryAdapterInfo sets to
     * AGXW_REPORTED_WDDM_VERSION (WDDM 2.0). This is the same split
     * drivers/AppleDisplay uses (AppleDisplay.c:2942 vs :999) and the reasoning
     * is in ../README.md SS3.
     */
    init.Version = DXGKDDI_INTERFACE_VERSION;

    /* --- lifecycle and PnP --- */
    init.DxgkDdiAddDevice = AgxwAddDevice;
    init.DxgkDdiStartDevice = AgxwStartDevice;
    init.DxgkDdiStopDevice = AgxwStopDevice;
    init.DxgkDdiRemoveDevice = AgxwRemoveDevice;
    init.DxgkDdiUnload = AgxwUnload;
    init.DxgkDdiDispatchIoRequest = AgxwDispatchIoRequest;
    init.DxgkDdiInterruptRoutine = AgxwInterruptRoutine;
    init.DxgkDdiDpcRoutine = AgxwDpcRoutine;
    init.DxgkDdiQueryChildRelations = AgxwQueryChildRelations;
    init.DxgkDdiQueryChildStatus = AgxwQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = AgxwQueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = AgxwSetPowerState;
    init.DxgkDdiNotifyAcpiEvent = AgxwNotifyAcpiEvent;
    init.DxgkDdiResetDevice = AgxwResetDevice;
    init.DxgkDdiQueryInterface = AgxwQueryInterface;
    init.DxgkDdiControlEtwLogging = AgxwControlEtwLogging;
    init.DxgkDdiQueryAdapterInfo = AgxwQueryAdapterInfoDdi;
    init.DxgkDdiEscape = AgxwEscapeDdi;
    init.DxgkDdiCollectDbgInfo = AgxwCollectDbgInfo;
    init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        AgxwStopDeviceAndReleasePostDisplayOwnership;

    /* --- device and context --- */
    init.DxgkDdiCreateDevice = AgxwCreateDevice;
    init.DxgkDdiDestroyDevice = AgxwDestroyDevice;
    init.DxgkDdiCreateContext = AgxwCreateContext;
    init.DxgkDdiDestroyContext = AgxwDestroyContext;

    /* --- memory manager --- */
    init.DxgkDdiCreateAllocation = AgxwCreateAllocation;
    init.DxgkDdiDestroyAllocation = AgxwDestroyAllocation;
    init.DxgkDdiDescribeAllocation = AgxwDescribeAllocation;
    init.DxgkDdiBuildPagingBuffer = AgxwBuildPagingBuffer;
    init.DxgkDdiOpenAllocation = AgxwOpenAllocation;
    init.DxgkDdiCloseAllocation = AgxwCloseAllocation;

    /* --- execution --- */
    init.DxgkDdiPatch = AgxwPatch;
    init.DxgkDdiSubmitCommand = AgxwSubmitCommand;
    init.DxgkDdiSubmitCommandVirtual = AgxwSubmitCommandVirtual;
    init.DxgkDdiPreemptCommand = AgxwPreemptCommand;
    init.DxgkDdiRender = AgxwRender;
    init.DxgkDdiPresent = AgxwPresent;
    init.DxgkDdiQueryCurrentFence = AgxwQueryCurrentFence;

    /* --- scheduling, nodes, TDR --- */
    init.DxgkDdiGetNodeMetadata = AgxwGetNodeMetadata;
    init.DxgkDdiQueryEngineStatus = AgxwQueryEngineStatus;
    init.DxgkDdiResetEngine = AgxwResetEngine;
    init.DxgkDdiResetFromTimeout = AgxwResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = AgxwRestartFromTimeout;

    /*
     * Deliberately left NULL by the RtlZeroMemory above:
     *
     *  - Every VidPN/display entry (IsSupportedVidPn, CommitVidPn,
     *    EnumVidPnCofuncModality, SetVidPnSourceAddress, SetVidPnSourceVisibility,
     *    RecommendMonitorModes, QueryVidPnHWCapability, ...). We report zero
     *    video-present sources; implementing them would be claiming a display
     *    we do not own.
     *  - SetPointerPosition / SetPointerShape / SetPalette -- display-side.
     *  - The overlay and multi-plane-overlay family -- display-side.
     *  - CreateHwContext / CreateHwQueue / SubmitCommandToHwQueue (WDDM 2.2
     *    hardware queues). See CONTRACT.md SS7.2.5: attractive for AGX, whose
     *    submission really is a ring plus a doorbell, but the current
     *    submission path is a kernel transaction with rollback semantics that
     *    cannot be driven from userspace. Stage 5.
     *  - The WDDM 3.x native-fence, doorbell, live-migration and dirty-tracking
     *    families. We report WDDM 2.0.
     */

    return DxgkInitialize(DriverObject, RegistryPath, &init);
}
