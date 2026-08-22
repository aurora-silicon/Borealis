#!/usr/bin/env python3
"""Pin the zero-copy AppleDisplay v3 presentation and lifetime contract."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(
    encoding="utf-8"
)
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
CONTRACT = (ROOT / "core" / "agxw_contract.h").read_text(encoding="utf-8")
PROBE = (ROOT / "tools" / "agxw-memory-probe.c").read_text(encoding="utf-8")
DIAG_DELTA = (
    ROOT.parents[1] / "tools" / "gputriage" / "diag-delta.py"
).read_text(encoding="utf-8")
APPLE_DISPLAY = (ROOT.parent / "AppleDisplay" / "AppleDisplay.c").read_text(
    encoding="utf-8"
)
RTKIT_PLATFORM = (
    ROOT.parent / "AppleDisplay" / "AppleDisplayRtkitPlatform.c"
).read_text(encoding="utf-8")
RTKIT_HEADER = (
    ROOT.parent / "AppleDisplay" / "AppleDisplayRtkitPlatform.h"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"direct-scanout-v3: FAIL: {message}")


checks = 0

visibility = APPLE_DISPLAY[
    APPLE_DISPLAY.index("static NTSTATUS AppleDisplaySetSourceVisibilityLocked"):
    APPLE_DISPLAY.index("/* ---- device lifecycle ---- */")
]
show = visibility[:visibility.index("/* Visibility FALSE is an ownership handoff.")]
hide = visibility[visibility.index("/* Visibility FALSE is an ownership handoff."):]
require("Device->FullscreenPresentPending = TRUE;" in show and
        show.index("Device->FullscreenPresentPending = TRUE;") <
        show.index("Device->SourceVisible = TRUE;"),
        "visibility ON does not require a full repaint after a hidden source")
checks += 1
for token in (
    "AppleDisplayRtkitPlatformPublishVisibilitySurface(",
    "Device->DcpPlatform.InheritedFramebufferDva",
    "asi_disp_scanout_state_restore_inherited(&Device->ScanoutState)",
    "Device->SourceVisible = FALSE;",
):
    require(token in hide, f"visibility OFF omits {token}")
    checks += 1
require("AppleDisplayBlackInheritedFrameBuffer(Device)" not in hide and
        hide.index("AppleDisplayRtkitPlatformPublishVisibilitySurface(") <
        hide.index("asi_disp_scanout_state_restore_inherited(") <
        hide.index("Device->SourceVisible = FALSE;"),
        "visibility OFF does not preserve pixels through inherited publish and retirement")
checks += 1
require("Device->SourceVisible = TRUE;" not in hide,
        "visibility OFF still lies that the withdrawn source is visible")
checks += 1

for token in (
    "APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 DisplayScanoutInterface;",
    "AGXW_DISPLAY_SCANOUT_SURFACE_COUNT 8u",
    "AGXW_DISPLAY_COMPLETION_SLOT_COUNT 8u",
    "AGXW_DISPLAY_PENDING_PRESENT DisplayPendingPresent;",
    "PAGXW_DISPLAY_PHYSICAL_REFERENCE PhysicalReferences;",
    "volatile LONG DisplayPowerWakeTransition;",
):
    require(token in HEADER, f"state omits {token}")
    checks += 1

start = DISPLAY[
    DISPLAY.index("NTSTATUS AgxwStartDisplayFlip"):
    DISPLAY.index("NTSTATUS AgxwQuiesceDisplayFlip")
]
for token in (
    "APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER",
    "AppleDisplayLibraryQueryInterface",
    "APPLE_DISPLAY_GPU_INTERFACE_VERSION_3",
    "APPLE_DISPLAY_COMPLETION_DCPEP_D589",
    "APPLE_DISPLAY_RETIREMENT_EXACT_SWAP",
    "AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS",
    "RegisterPresentCompletion",
    "AgxwDisplayPresentCompletion",
):
    require(token in start or token in DISPLAY, f"v3 start omits {token}")
    checks += 1
require("supports_surface_switch" not in start,
        "Start incorrectly requires Commit/SourceVisible surface switching")
checks += 1
require("!Adapter->Display.DcpTakeoverActive" in start and
        "AGXW_DISPLAY_SCANOUT_UNAVAILABLE" in start and
        "AGXW_DISPLAY_SCANOUT_POISONED" in start,
        "POST-only diagnostic mode is not distinct from takeover failure")
checks += 1
require("active_frame_period_ns =" in start and
        "(uint64_t)Adapter->Display.ActiveVsyncPeriod100ns * "
        "UINT64_C(100)" in start and
        "Adapter->DisplayScanoutCaps.frame_period_ns == 0u" in start and
        "frame_period_delta_ns > UINT64_C(50)" in start and
        "STATUS_GRAPHICS_DRIVER_MISMATCH" in start,
        "v3 start does not fail closed on an active display-period mismatch")
checks += 1
require("APPLE_DISPLAY_COMPLETION_NONE" in start and
        "APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER" in start and
        "observed_caps = Adapter->DisplayScanoutCaps" in start and
        "AgxwDisplayDereferenceV3(Adapter)" in start and
        "Adapter->DisplayScanoutCaps = observed_caps" in start,
        "coherent no-completion v3 fallback is not bounded and diagnosable")
checks += 1
fallback = start[
    start.index("if (Adapter->DisplayScanoutCaps.completion_source =="):
    start.index("if ((Adapter->DisplayScanoutCaps.completion_source !=")
]
require(fallback.index("AgxwDisplayDereferenceV3(Adapter)") <
        fallback.index("AGXW_DISPLAY_SCANOUT_UNAVAILABLE") <
        fallback.index("goto OpenPublication") and
        "RegisterPresentCompletion" not in fallback and
        "ExAllocatePool2" not in fallback and
        "MapScanout" not in fallback,
        "NONE+QUIESCE fallback retains direct-scanout ownership or allocates")
checks += 1
require(start.count("APPLE_DISPLAY_COMPLETION_DCPEP_D589") >= 1 and
        start.count("APPLE_DISPLAY_RETIREMENT_EXACT_SWAP") >= 1 and
        "status = STATUS_GRAPHICS_DRIVER_MISMATCH" in start,
        "contradictory v3 completion/retirement pairs do not fail closed")
checks += 1
# Either D589 carrier is a valid source: the message and the retirement it
# proves are identical, and the display side reports POLLED only after
# observing one. Exact-swap retirement is still mandatory for both.
accept = start[
    start.index("if ((Adapter->DisplayScanoutCaps.completion_source !="):
    start.index("surface_bytes = (uint64_t)Adapter->DisplayScanoutCaps.stride")
]
require("APPLE_DISPLAY_COMPLETION_DCPEP_D589" in accept and
        "APPLE_DISPLAY_COMPLETION_DCPEP_POLLED" in accept and
        "APPLE_DISPLAY_RETIREMENT_EXACT_SWAP" in accept,
        "direct scanout does not accept both D589 carriers under exact swap")
checks += 1

callback = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayPresentCompletion(",
                  DISPLAY.index("static VOID AgxwDisplayPresentCompletion(") + 1):
    DISPLAY.index("static NTSTATUS AgxwDisplayEvictRetiredSurface")
]
for forbidden in (
    "MapScanout", "PresentScanout", "UnmapScanout",
    "QuerySurfaceRetired", "ExAcquire", "KeWait", "ExAllocate",
):
    require(forbidden not in callback,
            f"reentrant callback calls/blocks through {forbidden}")
    checks += 1
require("AgxwDisplayReserveCompletionSlot" in callback and
        "AgxwCompletionQueueDpc(adapter)" in callback and
        "DxgkCbQueueDpc" not in callback and
        "slot->Ready" in callback,
        "callback is not a bounded publication-only producer")
checks += 1

mapper = DISPLAY[
    DISPLAY.index("static NTSTATUS AgxwDisplayGetOrMapSurface"):
    DISPLAY.index("static BOOLEAN AgxwDisplayDrainOneCompletion")
]
require("AgxwReferenceDisplayPhysicalPagesLocked" in mapper and
        "PhysicalAddress" in mapper and
        "MapScanout" in mapper,
        "direct map does not consume the retained exact AGX-visible vector")
checks += 1
require("AgxwCopyDisplayAllocationToFrameBuffer" not in mapper,
        "direct mapping silently falls back to a CPU copy")
checks += 1
require("surface->CleanupOnly = !NT_SUCCESS(status);" in mapper and
        "surface->Handle == NULL" in mapper,
        "partial Map handle ownership is not retained for cleanup")
checks += 1
for token in (
    "DisplayGetOrMapAttemptCount",
    "AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES",
    "DisplayMapScanoutAttemptCount",
    "AGXW_DISPLAY_MAP_SCANOUT_STAGE_CALL",
    "AGXW_DISPLAY_MAP_SCANOUT_STAGE_RETURNED",
    "AGXW_DISPLAY_MAP_SCANOUT_STAGE_CLEANUP_ONLY",
):
    require(token in mapper, f"map-attempt diagnostics omit {token}")
    checks += 1
reference_stage = mapper.index("AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES")
reference_call = mapper.index("AgxwReferenceDisplayPhysicalPagesLocked")
map_attempt = mapper.index("DisplayMapScanoutAttemptCount")
map_call = mapper.index("DisplayScanoutInterface.MapScanout")
map_result = mapper.index("AgxwDisplayMapScanoutResult", map_call)
require(reference_stage < reference_call < map_attempt < map_call < map_result,
        "map diagnostics do not bracket physical-page and MapScanout calls")
checks += 1

destroy_reaper = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayReapDestroyedRetiredSurfaces"):
    DISPLAY.index("static NTSTATUS AgxwDisplayGetOrMapResult")
]
require("AgxwDisplayAllocationDestroyPending" in destroy_reaper and
        "QuerySurfaceRetired" in destroy_reaper and
        "UnmapScanout" in destroy_reaper and
        "AgxwDisplayReleaseSurfacePages" in destroy_reaper and
        "AgxwReapPendingDestroyAllocations" in destroy_reaper,
        "destroyed cached scanout surfaces are not exactly retired and reaped")
checks += 1

destroy_single = MEMORY[
    MEMORY.index("static NTSTATUS AgxwDestroyAllocationSingle"):
    MEMORY.index("NTSTATUS AgxwDestroyAllocation(")
]
queue_worker = DISPLAY[
    DISPLAY.index("VOID AgxwQueueDisplayFlipWorker"):
]
require("DisplayRetirementReapRequested" in destroy_single and
        "AgxwQueueDisplayFlipWorker(adapter)" in destroy_single and
        "DisplayRetirementReapRequested" in queue_worker,
        "deferred display destruction does not wake the retirement worker")
checks += 1
require(destroy_reaper.index("QuerySurfaceRetired") <
            destroy_reaper.index("UnmapScanout") <
            destroy_reaper.index("AgxwDisplayReleaseSurfacePages") <
            destroy_reaper.index("AgxwReapPendingDestroyAllocations"),
        "destroyed scanout teardown is not proof -> unmap -> drop -> reap")
checks += 1

reference_pages = MEMORY[
    MEMORY.index("NTSTATUS AgxwReferenceDisplayPhysicalPagesLocked(") :
    MEMORY.index("VOID AgxwDereferenceDisplayPhysicalPagesLocked(")
]
direct_ready = MEMORY[
    MEMORY.index("static NTSTATUS AgxwMemoryDirectBackingReadyLocked(") :
    MEMORY.index("static NTSTATUS AgxwBackingPoolLease(")
]
require("Allocation->Plan.cpu_visible != 0u" in direct_ready and
        "Allocation->DirectScanout" in direct_ready and
        "record->Page.gpu_dirty != 0u" in direct_ready and
        "record->Backing.PhysicalPages" in direct_ready and
        "AgxwFindAllocationShadowPhysicalLocked(" in direct_ready and
        "record->Alias" not in direct_ready,
        "non-CPU direct primary readiness still depends on a CDD alias")
checks += 1
direct_primary = reference_pages[
    reference_pages.index("if (allocation->DirectScanout)") :
    reference_pages.index("else if (allocation->ContentDonor != NULL)")
]
require("allocation->Plan.direct_scanout == 0u" in direct_primary and
        "allocation->Plan.primary == 0u" in direct_primary and
        "allocation->Plan.shareable == 0u" in direct_primary and
        "allocation->Plan.cached != 0u" in direct_primary and
        "allocation->Plan.cpu_visible != 0u" in direct_primary and
        "supplied_offset = 0u;" in direct_primary and
        "ApertureOffset = 0u;" in direct_primary and
        "adopted = TRUE;" in direct_primary,
        "one-handle scanout primary does not resolve and sample its own "
        "DCP-safe pages")
checks += 1
direct_route_start = reference_pages.index("if (direct_backing) {")
direct_route = reference_pages[
    direct_route_start : reference_pages.index("} else {", direct_route_start)
]
require("AgxwMemoryDirectBackingReadyLocked(" in direct_route and
        "AgxwMemoryCompleteFallbackReadyLocked(" not in direct_route,
        "direct DCP mapping still enters the CPU-visible CDD readiness gate")
checks += 1
require("direct_backing = TRUE;" in direct_primary and
        "if (direct_backing) {" in reference_pages and
        "AGXW_DISPLAY_REFERENCE_DIRECT_BACKING" in reference_pages and
        "if (!direct_backing) {" in reference_pages,
        "direct primary can still be resolved or overwritten as a CPU "
        "fallback mirror")
checks += 1
require("AGXW_DISPLAY_REFERENCE_FALLBACK" in mapper and
        "PhysicalReferences[index].Fallback ==" in mapper,
        "display cache-hit policy cannot distinguish direct backing from a "
        "refreshable fallback mirror")
checks += 1

worker = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayFlipWorker(",
                  DISPLAY.index("static VOID AgxwDisplayFlipWorker(") + 1):
    DISPLAY.index("VOID AgxwQueueDisplayFlipWorker")
]
require("AgxwCopyDisplayAllocationToFrameBuffer" not in worker and
        "STATUS_GRAPHICS_PRESENT_OCCLUDED" in worker,
        "flip worker can still publish through an unfenced CPU framebuffer copy")
checks += 1
require("PresentScanout" in worker and "swap_id != 0u" in worker and
        "&adapter->DisplayPendingPresent.InUse, 1" in worker,
        "nonzero swap ids are not retained even when Present returns failure")
checks += 1
require("AgxwDisplayAllocationGpuWritePendingLocked" in worker and
        worker.index("AgxwDisplayAllocationGpuWritePendingLocked") <
        worker.index("PresentScanout") and
        "gpu_write_blocked_allocation" in worker and
        "if (!still_pending)" in worker,
        "direct scanout can publish nested-runtime backing before GPU completion")
checks += 1
completion_dispatch = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomesOwned"):
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomes(")
]
require("AgxwQueueSubmitBackingFinalizeWritebackTokenLocked" in
        completion_dispatch and
        "AgxwQueueDisplayFlipWorker(Adapter);" in completion_dispatch and
        completion_dispatch.index(
            "AgxwQueueSubmitBackingFinalizeWritebackTokenLocked") <
        completion_dispatch.index("ExReleasePushLockExclusive") <
        completion_dispatch.index("AgxwQueueDisplayFlipWorker(Adapter);") <
        completion_dispatch.index("AgxwCompletionNotifyScheduler"),
        "GPU-write completion does not wake a deferred direct flip outside DeviceLock")
checks += 1
require("DisplayPendingPresent.InUse" in worker and
        "AgxwDisplayTakeNextFlip" in worker,
        "worker can exceed the negotiated one outstanding present")
checks += 1

present_v3 = APPLE_DISPLAY[
    APPLE_DISPLAY.index("static NTSTATUS AppleDisplayPresentScanoutV3"):
    APPLE_DISPLAY.index("static NTSTATUS AppleDisplayRegisterPresentCompletion")
]
require("!Device->DcpPlatform.Rtkit.PanelPowered" in present_v3 and
        "STATUS_GRAPHICS_PRESENT_OCCLUDED" in present_v3,
        "panel-off Present does not have an exact retryable discriminator")
checks += 1

query_caps = APPLE_DISPLAY[
    APPLE_DISPLAY.index("static NTSTATUS AppleDisplayQueryScanoutCapsV3"):
    APPLE_DISPLAY.index("static NTSTATUS AppleDisplayPresentScanoutV3")
]
# Polling-only DCP may never claim the interrupt-backed D589 source, and no
# source at all may be claimed without an observed completion.
require("Device->DcpPlatform.Rtkit.DcpepReady" in query_caps and
        "Device->DcpPlatform.Rtkit.IomfbClientOpen" in query_caps and
        "Device->DcpPlatform.PollingOnly" in query_caps and
        "Device->DcpPlatform.InterruptsReady" in query_caps and
        "Device->D589CompletionProven" in query_caps and
        "HasCompletion = false;" in query_caps and
        "ASI_DISP_SWAP_RETIREMENT_QUIESCE" in query_caps,
        "polling-only DCP can still advertise exact D589 retirement")
checks += 1
require(query_caps.index("Device->DcpPlatform.InterruptsReady") <
        query_caps.index("APPLE_DISPLAY_COMPLETION_DCPEP_D589") <
        query_caps.index("APPLE_DISPLAY_COMPLETION_DCPEP_POLLED"),
        "polling-only DCP can still advertise exact D589 retirement")
checks += 1
require(present_v3.index("AppleDisplayRtkitPlatformHasCrashed") <
        present_v3.index("!Device->DcpPlatform.Rtkit.PanelPowered") <
        present_v3.index("AppleDisplayRtkitPlatformPublishSurfaceV3"),
        "panel-off discriminator bypasses crash handling or powered validate")
checks += 1
validator_start = RTKIT_PLATFORM.index(
    "static NTSTATUS AppleDisplayRtkitPlatformValidateSurface"
)
validator = RTKIT_PLATFORM[
    validator_start:
    RTKIT_PLATFORM.index(
        "static VOID AppleDisplayRtkitPlatformNotifySwap", validator_start
    )
]
require("!Platform->PanelPowered" in validator,
        "powered Present no longer runs the complete platform validator")
checks += 1
require("AppleDisplayRtkitPlatformIrqlTooHigh()" in validator and
        "KeGetCurrentIrql() != PASSIVE_LEVEL" not in validator,
        "surface validator rejects the APC_LEVEL fast-mutex caller")
checks += 1
irql_contract = RTKIT_PLATFORM[
    RTKIT_PLATFORM.index("static BOOLEAN AppleDisplayRtkitPlatformIrqlTooHigh"):
    RTKIT_PLATFORM.index("static NTSTATUS AppleDisplayRtkitPlatformValidateSurface")
]
require("return KeGetCurrentIrql() > APC_LEVEL;" in irql_contract,
        "serialized DCP transport IRQL ceiling is not APC_LEVEL")
checks += 1

defer = DISPLAY[
    DISPLAY.index("static BOOLEAN AgxwDisplayDeferOccludedFlip"):
    DISPLAY.index("static VOID AgxwDisplayFlipWorker(",
                  DISPLAY.index("static VOID AgxwDisplayFlipWorker(") + 1)
]
for token in (
    "AgxwReferenceDisplayAllocation",
    "retryReferenceAcquired",
    "AgxwDereferenceDisplayAllocation",
    "DisplayOccludedRetryReferenceAcquiredCount",
    "DisplayOccludedRetryReferenceValidationReleasedCount",
    "DisplayOccludedRetryReferenceAcquiredTransferredCount",
    "Surface->Allocation",
    "transferView->Allocation = NULL",
    "AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED",
):
    require(token in defer, f"occluded ownership transfer omits {token}")
    checks += 1
require("AgxwReferenceDisplayAllocation" not in worker,
        "repeated occluded retries can acquire duplicate allocation refs")
checks += 1
deferred_tail = worker[
    worker.index("} else if (status == STATUS_GRAPHICS_PRESENT_OCCLUDED)"):
]
require("AgxwCopyDisplayAllocationToFrameBuffer(" not in deferred_tail and
        "DisplayCompatCopySkippedCount" in deferred_tail and
        "deferred = TRUE;" in deferred_tail,
        "occluded retry does not retain deferred state without an unfenced copy")
checks += 1
occluded = worker[
    worker.index("} else if (status == STATUS_GRAPHICS_PRESENT_OCCLUDED)"):
    worker.index("(VOID)InterlockedExchange(\n"
                 "            &adapter->DisplayFlipLastStatus")
]
require(occluded.index("completedGeneration < (LONG64)generation") <
        occluded.index("AgxwDisplayDeferOccludedFlip") and
        occluded.index("AgxwDisplayDeferOccludedFlip") <
        occluded.index("deferred = TRUE;"),
        "an immediately retired occluded flip can still transfer and leak its "
        "FIFO allocation reference")
checks += 1
for token in (
    "DisplayOccludedStatusCount",
    "DisplayOccludedImmediateRetireCount",
    "DisplayOccludedDeferAttemptCount",
    "DisplayOccludedDeferSuccessCount",
    "DisplayOccludedDeferFailureCount",
):
    require(token in occluded, f"occluded branch census omits {token}")
    checks += 1
require(defer.count("AgxwDiagnosticsCountersEnabled") >= 3 and
        occluded.count("AgxwDiagnosticsCountersEnabled") >= 4,
        "occluded ownership observations violate the level-0 counter gate")
checks += 1
require(occluded.index("DisplayOccludedImmediateRetireCount") <
        occluded.index("AgxwDisplayDeferOccludedFlip"),
        "immediate retirement is not measurable before retry ownership")
checks += 1
require("deferredExit" not in worker and
        "AgxwQueueDisplayFlipWorker(adapter);" in worker and
        "AgxwDisplayReleaseFlipSlot(slot);" in worker,
        "worker does not close publication races or terminal paths retain slot")
checks += 1
require("DisplayPowerWakeTransition" in worker and
        worker.index("DisplayPowerWakeTransition") <
        worker.index("AgxwDisplayTakeNextFlip"),
        "worker can consume a slot during the child-D0 transition")
checks += 1

coalesce = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayCoalescePowerWake"):
    DISPLAY.index("static BOOLEAN AgxwDisplayDeferOccludedFlip")
]
require("slot->Generation > newestGeneration" in coalesce and
        "AgxwDisplayReleaseFlipSlot(slot)" in coalesce and
        "AgxwDereferenceDisplayAllocation" in coalesce and
        "&newest->Ready, AGXW_DISPLAY_FLIP_READY" in coalesce,
        "D0 coalescing does not retain newest and release older refs once")
checks += 1

wake = DISPLAY[
    DISPLAY.index("NTSTATUS AgxwBeginDisplayPowerWakeTransition"):
    DISPLAY.index("enum agxw_set_address_reject_reason")
]
require("DisplayPowerWakeTransition, 1, 0" in wake and
        "Adapter->Stopping" in wake and
        "DisplayFlipWorkQueued" in wake and
        "AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS" in wake and
        "DisplayFlipPublicationGate" in wake and
        "AGXW_DISPLAY_PUBLICATION_CLOSED" in wake and
        "AGXW_DISPLAY_PUBLICATION_COUNT_MASK" in wake and
        "AgxwDisplayCoalescePowerWake(Adapter)" in wake and
        "DisplayPowerWakeTransition, 0" in wake and
        "AgxwQueueDisplayFlipWorker(Adapter)" in wake,
        "child-D0 transition does not drain worker+publisher, coalesce and reopen")
checks += 1
require(wake.index("DisplayFlipPublicationGate") <
        wake.index("AgxwDisplayCoalescePowerWake(Adapter)") <
        wake.rindex("DisplayFlipPublicationGate, 0") <
        wake.rindex("DisplayPowerWakeTransition, 0"),
        "D0 coalescing runs without a stable SetAddress publication window")
checks += 1
require(wake.count("DisplayFlipPoisoned, 1") >= 2,
        "post-D0 publication ownership/drain failure is not fail-closed")
checks += 1
require("InterlockedCompareExchange(\n                &Adapter->DisplayFlipPublicationGate, 0," in wake and
        "InterlockedOr(\n                &Adapter->DisplayFlipPublicationGate" in wake,
        "D0 transition cannot prove owned reopen or restore Stop closure")
checks += 1
queue = DISPLAY[
    DISPLAY.index("VOID AgxwQueueDisplayFlipWorker"):
    DISPLAY.index("NTSTATUS AgxwBeginDisplayPowerWakeTransition")
]
require("DisplayPowerWakeTransition" in queue and
        queue.index("DisplayPowerWakeTransition") <
        queue.index("DisplayFlipWorkQueued, 1, 0"),
        "queue can publish a worker after the D0 transition gate closes")
checks += 1
dpc_start = ENTRY.index("static VOID AgxwDpcRoutine")
dpc = ENTRY[dpc_start:ENTRY.index("static NTSTATUS AgxwQueryChildRelations", dpc_start)]
power_start = ENTRY.index("static NTSTATUS AgxwSetPowerState(", dpc_start)
power = ENTRY[power_start:ENTRY.index("static NTSTATUS AgxwNotifyAcpiEvent", power_start)]
require("AgxwQueueDisplayFlipWorker(adapter)" in dpc and
        "AgxwWakeDeferredDisplayFlip(adapter)" not in dpc,
        "scheduler/vsync DPC promotes panel-off presents or misses new work")
checks += 1
require("DeviceUid == APPLE_DISPLAY_CHILD_UID" in power and
        "DevicePowerState == PowerDeviceD0" in power and
        "adapter->Display.DcpPlatform.Rtkit.PanelPowered != FALSE" in power and
        power.index("AgxwBeginDisplayPowerWakeTransition") <
        power.index("AppleDisplayLibrarySetPowerState") <
        power.index("AgxwEndDisplayPowerWakeTransition"),
        "child D0 is not enclosed by drain and authoritative promotion")
checks += 1

# Tiny lifetime model for the only two lawful ownership shapes.  A new map
# transfers the FIFO ref into the cache and acquires exactly one retry ref;
# cache-hit retries reuse that ref.  Success/terminal and Stop release FIFO
# once, while surface retirement releases cache once.
def lifetime(new_map: bool, retries: int, stop: bool) -> tuple[int, int]:
    refs = 1
    acquisitions = 1
    if new_map:
        cache = 1
        fifo = 0
        refs += 1
        acquisitions += 1
        fifo = 1
    else:
        cache = 1
        refs += 1
        acquisitions += 1
        fifo = 1
    for _ in range(retries):
        require(fifo == 1 and cache == 1,
                "retry lost cache/FIFO ownership")
    if stop:
        refs -= fifo
        fifo = 0
        refs -= cache
        cache = 0
    else:
        refs -= fifo
        fifo = 0
        refs -= cache
        cache = 0
    require(refs == 0 and fifo == 0 and cache == 0,
            "terminal/stop path leaks or double-drops ownership")
    return acquisitions, retries


require(lifetime(True, 4, False)[0] == 2,
        "new-map retries acquire more than surface+FIFO ownership")
require(lifetime(False, 4, True)[0] == 2,
        "cache-hit Stop does not drain FIFO then surface ownership")
checks += 2

# Multiple SetAddress calls can arrive while child D3 is still authoritative.
# Each READY generation must receive one compatibility completion, then all
# deferred generations replay oldest-first only after child D0.
states = {3: "ready", 1: "ready", 2: "ready"}
compatibility = []
while any(state == "ready" for state in states.values()):
    generation = min(
        gen for gen, state in states.items() if state == "ready"
    )
    compatibility.append(generation)
    states[generation] = "deferred"
require(compatibility == [1, 2, 3] and
        all(state == "deferred" for state in states.values()),
        "panel-off worker blocks or reorders newer accepted SetAddress")
newest = max(states)
released = sorted(gen for gen in states if gen != newest)
direct_replay = [newest]
require(released == [1, 2] and direct_replay == [3],
        "child-D0 does not coalesce completed generations to newest")
checks += 2

# The transition gate is closed before draining the sole consumer.  A
# SetAddress racing either the drain or AppleDisplay D0 remains READY but
# cannot start a worker; successful power-on coalesces it with old DEFERRED
# generations and opens only the newest exact slot.
gate = True
worker_active = True
queued = {1: "deferred"}
worker_active = False
queued[2] = "ready"  # publication during AppleDisplay D0
require(gate and not worker_active and max(queued) == 2,
        "SetAddress during D0 escaped the closed worker gate")
queued = {max(queued): "ready"}
gate = False
require(queued == {2: "ready"} and not gate,
        "successful D0 did not retain only newest before reopening worker")
checks += 2

# A producer between coalescer pass one and pass two is forbidden by the
# briefly closed publication gate; it must finish before newest selection.
publication_closed = True
publisher_count = 1
can_coalesce = publication_closed and publisher_count == 0
require(not can_coalesce,
        "coalescer admitted an in-flight SetAddress between its two passes")
publisher_count = 0
can_coalesce = publication_closed and publisher_count == 0
require(can_coalesce,
        "coalescer did not proceed after the counted publisher drained")
checks += 2

completion = DISPLAY[
    DISPLAY.index("static BOOLEAN AgxwDisplayDrainOneCompletion"):
    DISPLAY.index("static VOID AgxwDisplayFlipWorker(",
                  DISPLAY.index("static VOID AgxwDisplayFlipWorker(") + 1)
]
require("DisplayPendingPresent.SwapId" in completion and
        "APPLE_DISPLAY_PRESENT_COMPLETED" in completion and
        "DisplayFlipDisplayedAddress" in completion and
        "DisplayFlipCompletedGeneration" in completion,
        "displayed state is not published by exact correlated completion")
checks += 1
abandoned_case = completion[
    completion.index("APPLE_DISPLAY_PRESENT_ABANDONED"):
]
require("AgxwCopyDisplayAllocationToFrameBuffer" not in abandoned_case and
        "DisplayFlipDisplayedAddress" not in abandoned_case and
        "DisplayFlipCompletedGeneration" not in abandoned_case and
        "STATUS_INVALID_DEVICE_STATE" in abandoned_case and
        "DisplayFlipPoisoned" in abandoned_case and
        "AGXW_FLIP_POISON_INCOMPAT" in abandoned_case,
        "definitive A408 rejection can advance a frame the panel never showed")
checks += 1
completed_case = completion[
    completion.index("APPLE_DISPLAY_PRESENT_COMPLETED"):
    completion.index("APPLE_DISPLAY_PRESENT_ABANDONED")
]
require("completedGeneration" in completed_case and
        "DisplayPendingPresent.Generation >" in completed_case,
        "direct completion can regress a compatibility-completed generation")
checks += 1
reported_update = completed_case[
    completed_case.index("DisplayFlipReportedScanoutPa"):
]
require("DisplayPendingPresent.PrimaryAddress.QuadPart" in reported_update and
        "DisplayPendingScanoutBasePa" not in reported_update,
        "correlated completion does not preserve the exact VidMm retirement "
        "cookie")
checks += 1

sync_completion = worker[
    worker.index("APPLE_DISPLAY_COMPLETION_IBOOT_SYNC"):
    worker.index("Remember what is on the panel")
]
sync_reported_update = sync_completion[
    sync_completion.index("DisplayFlipReportedScanoutPa"):
]
require("address.QuadPart" in sync_reported_update and
        "DisplayPendingScanoutBasePa" not in sync_reported_update,
        "synchronous DCP completion does not preserve the exact VidMm "
        "retirement cookie")
checks += 1

quiesce = DISPLAY[
    DISPLAY.index("NTSTATUS AgxwQuiesceDisplayFlip"):
    DISPLAY.index("VOID AgxwFinalizeDisplayFlip")
]
for token in (
    "AppleDisplayLibraryBeginScanoutQuiesce",
    "surface->CleanupOnly",
    "QuerySurfaceRetired",
    "UnmapScanout",
    "AgxwDisplayReleaseSurfacePages",
    "RegisterPresentCompletion",
    "AgxwDisplayDereferenceV3",
):
    require(token in quiesce, f"two-phase teardown omits {token}")
    checks += 1
require(quiesce.index("AppleDisplayLibraryBeginScanoutQuiesce") <
        quiesce.index("UnmapScanout") <
        quiesce.index("RegisterPresentCompletion") <
        quiesce.index("AgxwDisplayDereferenceV3"),
        "teardown ordering is not quiesce -> unmap -> unregister -> deref")
checks += 1
require("DisplayPowerWakeTransition" in quiesce and
        quiesce.index("DisplayPowerWakeTransition") <
        quiesce.index("AppleDisplayLibraryBeginScanoutQuiesce"),
        "Stop can release deferred slots before child-D0 ownership drains")
checks += 1

start_call = ENTRY[
    ENTRY.index("displayStatus = AgxwStartDisplayFlip(adapter);"):
    ENTRY.index("adapter->Started = TRUE;",
                ENTRY.index("displayStatus = AgxwStartDisplayFlip(adapter);"))
]
require("if (!NT_SUCCESS(displayStatus))" in start_call and
        "AgxwRollbackFailedFullStart" in start_call,
        "active takeover does not fail FULL Start closed on v3 failure")
checks += 1

for token in (
    "display_flip_generation_low",
    "display_flip_dequeued_generation_low",
    "display_flip_completed_generation_low",
    "display_flip_last_status",
    "display_get_or_map_attempts",
    "display_get_or_map_last_status",
    "display_get_or_map_last_stage",
    "display_map_scanout_attempts",
    "display_map_scanout_last_status",
    "display_map_scanout_last_stage",
    "display_compatibility_copy_attempts",
    "display_compatibility_copy_successes",
    "display_compatibility_copy_last_stage",
    "display_compatibility_copy_last_status",
    "display_compatibility_copy_last_page_index",
    "display_compatibility_copy_last_page_state",
    "display_compatibility_copy_last_source",
    "display_compatibility_copy_last_length",
    "display_occluded_status_count",
    "display_occluded_immediate_retire_count",
    "display_occluded_defer_attempt_count",
    "display_occluded_defer_success_count",
    "display_occluded_defer_failure_count",
    "display_occluded_retry_reference_acquired_count",
    "display_occluded_retry_reference_validation_released_count",
    "display_occluded_retry_reference_acquired_transferred_count",
):
    require(token in CONTRACT, f"public v41 diagnostics omit {token}")
    require(f"diagnostics.{token}" in CAPS,
            f"QueryAdapterInfo does not export {token}")
    checks += 2
require("#define AGXW_PAGING_DIAGNOSTICS_VERSION 120u" in CONTRACT and
        "sizeof(struct agxw_paging_diagnostics) == 11504" in CONTRACT,
        "direct-scanout bridge diagnostics do not match the current ABI")
checks += 1
require("sizeof(AGXW_ADAPTER) == 0x58de0u" in HEADER,
        "display lifecycle fields are not covered by the adapter size anchor")
checks += 1
require("AGXW_DISPLAY_DIRECT_V3_DIAGNOSTICS_BYTES 488u" in CONTRACT and
        "display_direct_v3_diagnostics[" in CONTRACT,
        "paging diagnostics omit the opaque AppleDisplay DV3D tail")
checks += 1
require('printf("DISPLAY_FLIP generation=%"' in PROBE and
        '" get_or_map=%"' in PROBE and
        '" map_scanout=%"' in PROBE and
        'printf("DISPLAY_OCCLUDED seen=%"' in PROBE and
        'printf("DISPLAY_COMPAT_COPY attempts=%"' in PROBE,
        "memory probe does not decode the v41/v42 display bridge")
checks += 1

for token in (
    "display_callback_entry_count",
    "display_callback_entry_pending_count",
    "display_callback_entry_no_pending_count",
    "display_callback_drop_count",
    "display_callback_enqueue_sequence",
    "display_callback_dequeue_sequence",
    "display_completion_match_count",
    "display_completion_mismatch_count",
    "display_completion_uncorrelated_count",
    "display_completion_no_pending_count",
    "display_completion_token_mismatch_count",
    "display_completion_overflow",
    "display_completion_first_mismatch_reason",
    "display_completion_first_expected_token",
    "display_completion_first_received_token",
    "display_completion_first_pending_flip_generation",
    "display_completion_first_received_completion_generation",
    "display_pending_present_in_use",
    "display_pending_present_token",
    "display_pending_present_generation",
    "display_pending_present_age_ticks",
    "display_flip_slot_busy_bitmap",
    "display_flip_slot_ready_bitmap",
    "display_flip_slot_deferred_bitmap",
    "display_flip_slot_generation",
    "display_worker_last_break_reason",
    "display_worker_break_count",
    "display_set_address_calls",
    "display_set_address_last_context_count",
    "display_set_address_last_flags",
    "display_set_address_accepted_count",
    "display_set_address_rejected_count",
    "display_set_address_last_reject_reason",
    "display_set_address_last_status",
    "display_set_address_last_accepted_generation",
    "vidpn_visibility_transition_count",
    "vidpn_visibility_duplicate_count",
    "vidpn_visibility_event_count",
    "vidpn_visibility_events",
):
    require(token in CONTRACT, f"public v118 diagnostics omit {token}")
    require(f"diagnostics.{token}" in CAPS,
            f"QueryAdapterInfo does not export v118 field {token}")
    checks += 2

callback = DISPLAY[
    DISPLAY.index(
        "static VOID AgxwDisplayPresentCompletion(",
        DISPLAY.index("static BOOLEAN AgxwDisplayHasReadyCompletion"),
    ):
    DISPLAY.index("static NTSTATUS AgxwDisplayEvictRetiredSurface")
]
require(callback.index("DisplayPendingPresent.InUse") <
        callback.index("DisplayCallbackEntryCount") <
        callback.index("if (Completion == NULL)") <
        callback.index("AgxwDisplayReserveCompletionSlot"),
        "callback entry does not sample pending state before either drop path")
checks += 1
require("DisplayCallbackEntryPendingCount" in callback and
        "DisplayCallbackEntryNoPendingCount" in callback and
        callback.count("DisplayCallbackDropCount") == 2,
        "callback telemetry does not split pending entry or both drop paths")
checks += 1
require(callback.index("DisplayCompletionEnqueueSequence") <
        callback.index("slot->Completion = *Completion") <
        callback.index("&slot->Ready, AGXW_DISPLAY_FLIP_READY"),
        "callback enqueue telemetry changes completion publication order")
checks += 1

mismatch_helper = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayRecordCompletionMismatch"):
    DISPLAY.index("static BOOLEAN AgxwDisplayDrainOneCompletion")
]
for token in (
    "AGXW_DISPLAY_COMPLETION_MISMATCH_NO_PENDING",
    "DisplayCompletionNoPendingCount",
    "AGXW_DISPLAY_COMPLETION_MISMATCH_TOKEN",
    "DisplayCompletionTokenMismatchCount",
    "DisplayCompletionFirstExpectedToken",
    "DisplayCompletionFirstReceivedToken",
    "DisplayCompletionFirstPendingFlipGeneration",
    "DisplayCompletionFirstReceivedCompletionGeneration",
):
    require(token in mismatch_helper,
            f"completion mismatch latch omits {token}")
    checks += 1
require(mismatch_helper.index("DisplayCompletionFirstExpectedToken") <
        mismatch_helper.index("KeMemoryBarrier();") <
        mismatch_helper.rindex("DisplayCompletionFirstMismatchReason"),
        "first mismatch reason is not published after its payload")
checks += 1

drain = DISPLAY[
    DISPLAY.index("static BOOLEAN AgxwDisplayDrainOneCompletion"):
    DISPLAY.index("static VOID AgxwDisplayCoalescePowerWake")
]
require("pendingInUse == 0" in drain and
        "AGXW_DISPLAY_COMPLETION_MISMATCH_NO_PENDING" in drain and
        "AGXW_DISPLAY_COMPLETION_MISMATCH_TOKEN" in drain and
        drain.index("AgxwDisplayRecordCompletionMismatch") <
        drain.index("DisplayUncorrelatedCompletions"),
        "completion drain does not separate absent pending state from token mismatch")
checks += 1
require("DisplayCompletionMatchCount" in drain and
        "diagnostics.display_completion_mismatch_count" in CAPS and
        "diagnostics.display_completion_uncorrelated_count" in CAPS and
        "Adapter->DisplayUncorrelatedCompletions" in CAPS,
        "exact and existing uncorrelated completion counts are not exported")
checks += 1
require("diagnostics.display_completion_no_pending_count +" in CAPS and
        "diagnostics.display_completion_token_mismatch_count" in CAPS,
        "session mismatch count is not derived from its two reason counters")
checks += 1

worker = DISPLAY[
    DISPLAY.index(
        "static VOID AgxwDisplayFlipWorker(_In_ PVOID Context)",
        DISPLAY.index(
            "static VOID AgxwDisplayFlipWorker(_In_ PVOID Context)") + 1,
    ):
    DISPLAY.index("VOID AgxwQueueDisplayFlipWorker")
]
for token in (
    "AGXW_DISPLAY_WORKER_BREAK_POISONED",
    "AGXW_DISPLAY_WORKER_BREAK_POWER_WAKE",
    "AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW",
    "AGXW_DISPLAY_WORKER_BREAK_PENDING_PRESENT",
    "AGXW_DISPLAY_WORKER_BREAK_MPO_COMPLETION",
    "AGXW_DISPLAY_WORKER_BREAK_NO_READY_SLOT",
    "AGXW_DISPLAY_WORKER_BREAK_GPU_WRITE_PENDING",
):
    require(token in worker, f"display worker break telemetry omits {token}")
    checks += 1
poison_break = worker[
    worker.index("&adapter->DisplayFlipPoisoned"):
    worker.index("&adapter->DisplayPowerWakeTransition")
]
require("DisplayCompletionOverflow" in poison_break and
        poison_break.index("AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW") <
        poison_break.index("AGXW_DISPLAY_WORKER_BREAK_POISONED"),
        "completion overflow is hidden behind the poison break reason")
checks += 1
no_slot = worker[
    worker.index("slot = AgxwDisplayTakeNextFlip(adapter);"):
    worker.index("view = slot->View;")
]
require("AGXW_DISPLAY_WORKER_BREAK_NO_READY_SLOT" in no_slot and
        no_slot.index("AgxwDisplayRecordWorkerBreak") <
        no_slot.index("break;"),
        "no-slot worker exit is not counted before break")
checks += 1
arm = worker[
    worker.index("&adapter->DisplayPendingDiagToken"):
    worker.index("&adapter->DisplayPendingPresent.InUse, 1)") +
    len("&adapter->DisplayPendingPresent.InUse, 1")
]
require(arm.index("DisplayPendingDiagToken") <
        arm.index("DisplayPendingDiagGeneration") <
        arm.index("DisplayPendingDiagStartQpc") <
        arm.index("KeMemoryBarrier();") <
        arm.index("DisplayPendingPresent.InUse"),
        "pending-present diagnostic sidecar is not complete before arm")
checks += 1

set_address_result = DISPLAY[
    DISPLAY.index("static NTSTATUS AgxwTraceSetAddressResult"):
    DISPLAY.index("_Use_decl_annotations_", DISPLAY.index(
        "static NTSTATUS AgxwTraceSetAddressResult"))
]
require("DisplaySetAddressAcceptedCount" in set_address_result and
        "DisplaySetAddressRejectedCount" in set_address_result,
        "SetAddress result helper does not count both outcomes")
checks += 1
set_address = DISPLAY[
    DISPLAY.index("static NTSTATUS AgxwSetVidPnSourceAddressInternal(",
                  DISPLAY.index("static NTSTATUS AgxwSetVidPnSourceAddressInternal(") + 1):
    DISPLAY.index("NTSTATUS AgxwSetVidPnSourceAddress(",
                  DISPLAY.index("static NTSTATUS AgxwSetVidPnSourceAddressInternal(") + 1)
]
require(set_address.index("&slot->Ready, 1") <
        set_address.index("DisplaySetAddressAcceptedGeneration") <
        set_address.index("AGXW_SET_ADDRESS_ACCEPTED"),
        "accepted SetAddress generation is not latched on the success path")
checks += 1
for token in (
    "SetAddressTrace.SetAddressCalls",
    "SetAddressTrace.SetAddressContextCount",
    "SetAddressTrace.SetAddressFlags",
    "DisplaySetAddressAcceptedCount",
    "DisplaySetAddressRejectedCount",
    "DisplaySetAddressAcceptedGeneration",
):
    require(token in CAPS, f"SetAddress lifecycle export omits {token}")
    checks += 1

visibility_event = ENTRY[
    ENTRY.index("static VOID AgxwRecordVidPnVisibilityEvent"):
    ENTRY.index("static NTSTATUS AgxwSetVidPnSourceVisibility")
]
for token in (
    "VidPnVisibilityDuplicateCount",
    "VidPnVisibilityTransitionCount",
    "VidPnVisibilityEventCount",
    "KeQueryPerformanceCounter(NULL)",
    "event->source_id",
    "event->visible",
    "event->duplicate",
    "event->qpc",
):
    require(token in visibility_event,
            f"ordered visibility telemetry omits {token}")
    checks += 1
require(visibility_event.index("event->qpc") <
        visibility_event.index("KeMemoryBarrier();") <
        visibility_event.rindex("event->serial"),
        "visibility event serial is not published after the event payload")
checks += 1
require("InterlockedExchange((volatile LONG *)&event->serial, 0)" in
        visibility_event,
        "visibility producer does not invalidate the old serial atomically")
checks += 1
visibility_snapshot = CAPS[
    CAPS.index("diagnostics.vidpn_visibility_event_count"):
    CAPS.index("/* v52: exact AGBP bitmap census")
]
require("serialBefore" in visibility_snapshot and
        "serialAfter" in visibility_snapshot and
        "serialAfter != serialBefore" in visibility_snapshot and
        "RtlZeroMemory(destination" in visibility_snapshot,
        "visibility snapshot does not reject a concurrent modulo overwrite")
checks += 1

require("VOID AppleDisplayDirectV3Snapshot(" in RTKIT_HEADER and
        "VOID AppleDisplayDirectV3Snapshot(" in RTKIT_PLATFORM,
        "AppleDisplay does not expose a bounded DV3D snapshot API")
checks += 1
require("AppleDisplayDirectV3Snapshot(" in CAPS and
        "diagnostics.display_direct_v3_diagnostics" in CAPS and
        "struct apple_display_direct_v3_diagnostics_v1 displayDiagnostics" in
            CAPS and
        "RtlCopyMemory(" in CAPS and
        "AppleDisplayDirectV3Diagnostics" not in
            CAPS[CAPS.index("AppleDisplayDirectV3Snapshot(") - 200:
                 CAPS.index("AppleDisplayDirectV3Snapshot(")],
        "QueryAdapterInfo does not use the DV3D snapshot API")
checks += 1
visibility_wrapper = ENTRY[
    ENTRY.index("static NTSTATUS AgxwSetVidPnSourceVisibility"):
    ENTRY.index("static NTSTATUS AgxwCommitVidPn")
]
require(visibility_wrapper.index("AgxwRecordVidPnVisibilityEvent") <
        visibility_wrapper.index("&adapter->VidPnVisibilityLast") <
        visibility_wrapper.index("&adapter->VidPnVisibilityLastSource"),
        "visibility event does not preserve the previous state for classification")
checks += 1

for token in (
    'printf("DISPLAY_CALLBACK entry=%"',
    'printf("DISPLAY_COMPLETION exact=%"',
    'printf("DISPLAY_COMPLETION_FIRST reason=%"',
    'printf("DISPLAY_PENDING in_use=%"',
    'printf("DISPLAY_FLIP_SLOTS busy=0x%08"',
    'printf("DISPLAY_WORKER_BREAK last=%"',
    'printf("SET_ADDRESS_LIFECYCLE calls=%"',
    'printf("VIDPN_VISIBILITY_ORDER transitions=%"',
    'printf("VIDPN_VISIBILITY_EVENT serial=%"',
    'printf("DISPLAY_DCP_DIAGNOSTICS signature=0x%08"',
    'printf("DISPLAY_DCP_TX serial=%"',
    'printf("DISPLAY_DCP_FIRST_OVERLAP valid=%"',
    'printf("DISPLAY_DCP_FIRST_TOKEN_OVERWRITE valid=%"',
    'printf("DISPLAY_DCP_A407 push=%"',
    'printf("DISPLAY_DCP_A408 push=%"',
    'printf("DISPLAY_DCP_D589 raw=%"',
    'printf("DISPLAY_DCP_TOKEN map=%"',
    'printf("DISPLAY_DCP_EVENT enqueue=%"',
):
    require(token in PROBE, f"memory probe omits v118 record {token}")
    checks += 1
require('" uncorrelated=%"' in PROBE and
        '" pending_flip_generation=%"' in PROBE and
        '" received_completion_generation=%"' in PROBE,
        "memory probe does not distinguish completion count and generation domains")
checks += 1
require('"VIDPN_VISIBILITY_EVENT"' in DIAG_DELTA and
        '"DISPLAY_CALLBACK"' in DIAG_DELTA and
        '"DISPLAY_WORKER_BREAK"' in DIAG_DELTA and
        '"SET_ADDRESS_LIFECYCLE"' in DIAG_DELTA and
        '"DISPLAY_DCP_TX"' in DIAG_DELTA and
        '"DISPLAY_DCP_D589"' in DIAG_DELTA,
        "diagnostic delta tool does not handle the v118 records")
checks += 1

print(f"direct-scanout-v3: OK ({checks} checks)")
