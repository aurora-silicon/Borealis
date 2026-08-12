#!/usr/bin/env python3
"""Pin the zero-copy AppleDisplay v3 presentation and lifetime contract."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"direct-scanout-v3: FAIL: {message}")


checks = 0

for token in (
    "APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 DisplayScanoutInterface;",
    "AGXW_DISPLAY_SCANOUT_SURFACE_COUNT 8u",
    "AGXW_DISPLAY_COMPLETION_SLOT_COUNT 8u",
    "AGXW_DISPLAY_PENDING_PRESENT DisplayPendingPresent;",
    "PAGXW_DISPLAY_PHYSICAL_REFERENCE PhysicalReferences;",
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
        "AGXW_DISPLAY_SCANOUT_DIAGNOSTIC_CPU" in start and
        "AGXW_DISPLAY_SCANOUT_POISONED" in start,
        "POST-only diagnostic mode is not distinct from takeover failure")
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
    start.index("if (Adapter->DisplayScanoutCaps.completion_source !=")
]
require(fallback.index("AgxwDisplayDereferenceV3(Adapter)") <
        fallback.index("AGXW_DISPLAY_SCANOUT_DIAGNOSTIC_CPU") <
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
        "DxgkCbQueueDpc" in callback and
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

worker = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayFlipWorker(",
                  DISPLAY.index("static VOID AgxwDisplayFlipWorker(") + 1):
    DISPLAY.index("VOID AgxwQueueDisplayFlipWorker")
]
require("AGXW_DISPLAY_SCANOUT_DIAGNOSTIC_CPU" in worker and
        worker.count("AgxwCopyDisplayAllocationToFrameBuffer") == 1,
        "CPU copy is not confined to explicit diagnostic mode")
checks += 1
require("PresentScanout" in worker and "swap_id != 0u" in worker and
        "&adapter->DisplayPendingPresent.InUse, 1" in worker,
        "nonzero swap ids are not retained even when Present returns failure")
checks += 1
require("DisplayPendingPresent.InUse" in worker and
        "AgxwDisplayTakeNextFlip" in worker,
        "worker can exceed the negotiated one outstanding present")
checks += 1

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
require("APPLE_DISPLAY_PRESENT_ABANDONED" in completion and
        "DisplayFlipDisplayedAddress" not in completion[
            completion.index("APPLE_DISPLAY_PRESENT_ABANDONED"):],
        "abandoned present changes the displayed address")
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

start_call = ENTRY[
    ENTRY.index("displayStatus = AgxwStartDisplayFlip(adapter);"):
    ENTRY.index("adapter->Started = TRUE;",
                ENTRY.index("displayStatus = AgxwStartDisplayFlip(adapter);"))
]
require("if (!NT_SUCCESS(displayStatus))" in start_call and
        "AppleDisplayLibraryStopDevice" in start_call,
        "active takeover does not fail FULL Start closed on v3 failure")
checks += 1

print(f"direct-scanout-v3: OK ({checks} checks)")
