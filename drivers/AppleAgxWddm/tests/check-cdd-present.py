#!/usr/bin/env python3
"""Pin the bounded CDD shared-primary Present contract."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RENDER = (ROOT / "km/AppleAgxWddmRender.c").read_text()
MEMORY = (ROOT / "km/AppleAgxWddmMemory.c").read_text()
HEADER = (ROOT / "km/AppleAgxWddm.h").read_text()
CONTRACT = (ROOT / "core/agxw_contract.h").read_text()
CAPS = (ROOT / "km/AppleAgxWddmCaps.c").read_text()
PROBE = (ROOT / "tools/agxw-memory-probe.c").read_text()
CONTEXT = (ROOT / "km/AppleAgxWddmContext.c").read_text()
COMPLETION = (ROOT / "km/AppleAgxWddmCompletion.c").read_text()
SUBMIT = (ROOT / "km/AppleAgxWddmSubmit.c").read_text()
DISPLAY = (ROOT / "km/AppleAgxWddmDisplay.c").read_text()


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"cdd-present: FAIL: {message}")


gdi = RENDER[RENDER.index("if (context->InternalContext && context->GdiContext)") :]
ordinary = gdi.index("if (context->SystemContext || context->InternalContext")
require("AGXW_CDD_DMA_PRIVATE private_record;" in gdi[:ordinary] and
        "AGXW_CDD_DMA_MARKER marker;" in gdi[:ordinary],
        "internal GDI Present does not build a scheduler-owned packet")
require("pPresent->Flags.Value != UINT32_C(0x00000001)" in gdi and
        "pPresent->Flags.Value != UINT32_C(0x00000002)" in gdi,
        "CDD path admits flags beyond exact BLT or ColorFill")
require("#define AGXW_CDD_PRESENT_MAX_RECTS 64u" in HEADER and
        "pPresent->MultipassOffset = first_rect + rect_count;" in gdi and
        "STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER" in gdi,
        "CDD dirty-rectangle processing is not bounded/multipass")
require("DXGK_PRESENTALLOCATIONINFO *source_entry" in gdi and
        "pPresent->pAllocationInfo[DXGK_PRESENT_SOURCE_INDEX]" in gdi and
        "pPresent->pAllocationInfo[DXGK_PRESENT_DESTINATION_INDEX]" in gdi,
        "CDD path does not use the WDDM 2 Present allocation-info stride")
require("pPresent->pAllocationList[DXGK_PRESENT_SOURCE_INDEX]" not in gdi,
        "Present still indexes WDDM 2 allocation info with the legacy stride")
require("pPresent->pPatchLocationListOut += patch_count;" not in gdi and
        "D3DDDI_PATCHLOCATIONLIST patch_entries" not in gdi and
        "DXGK_PRESENT_SOURCE_INDEX" in gdi and
        "DXGK_PRESENT_DESTINATION_INDEX" in gdi and
        "pPresent->pDmaBufferPrivateData =" in gdi,
        "CDD Present does not publish the virtual no-patching packet")
require("AgxwExecuteCddPresent(" not in gdi[:ordinary],
        "CDD copy still executes before VidMm Patch residency")
for token in (
    "AGXW_CDD_REJECT_DMA_BUFFER",
    "AGXW_CDD_REJECT_PRIVATE_BUFFER",
):
    require(token in gdi[:ordinary],
            f"CDD resource shortage is not distinguished: {token}")

gdi_context = CONTEXT[
    CONTEXT.index("if (pCreateContext->Flags.GdiContext) {") :
    CONTEXT.index("pCreateContext->hContext = context;",
                  CONTEXT.index("if (pCreateContext->Flags.GdiContext) {"))
]
for token in (
    "PatchLocationListSize = 0u",
    "DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT",
    "sizeof(AGXW_CDD_DMA_PRIVATE)",
    "ContextInfo.Caps.NoPatchingRequired = 1u",
):
    require(token in gdi_context,
            f"GDI context does not request virtual residency: {token}")

execute = MEMORY[MEMORY.index("static NTSTATUS AgxwExecuteCddPresentInternal(") :]
resident_execute = MEMORY[
    MEMORY.index("NTSTATUS AgxwExecuteCddPresentResident(") :]
source_route = execute[
    execute.index("source = AgxwAllocationFromDriverHandle(") :
    execute.index("trace_stage = AGXW_CDD_EXECUTE_STAGE_SOURCE_RESOLVE;")
]
require("RequirePrimary && !Allocation->Plan.primary" in MEMORY,
        "CDD destination is not restricted to the selected primary")
require("if (source == NULL) {" in source_route and
        source_route.index("if (source == NULL) {") <
        source_route.index("source->FallbackRecords"),
        "CDD BLT does not reject an invalid source before dereference")
require("!UseResidentOffsets && SourceVirtualAddress != 0u" in source_route and
        "CopySource != NULL && source != NULL" in source_route and
        "source == NULL)" not in source_route[
            source_route.index("if (!UseResidentOffsets &&"):],
        "valid virtual CDD source does not select the linear GPU-VA route")
require("AgxwCddFormatsByteCompatible(" in execute and
        "SourceFormat == D3DDDIFMT_A8R8G8B8" in MEMORY and
        "SourceFormat == D3DDDIFMT_X8R8G8B8" in MEMORY and
        "DestinationFormat == D3DDDIFMT_A8R8G8B8" in MEMORY and
        "DestinationFormat == D3DDDIFMT_X8R8G8B8" in MEMORY and
        "SourceRect->right - SourceRect->left !=" in execute and
        "SourceRect->bottom - SourceRect->top !=" in execute,
        "CDD BLT does not restrict byte-compatible BGRA/no-stretch copies")
require("source->Format != destination->Format" not in execute,
        "CDD still rejects the byte-identical A8/X8 standard-surface pair")
require("source == destination" in execute,
        "unimplemented screen-to-screen overlap is not rejected")
require("AgxwResolveDisplayApertureOffsetLocked(" in MEMORY and
        "AGXW_CDD_ALIAS_PAGE_CAPACITY" in MEMORY and
        "MmMapLockedPagesSpecifyCache(" in MEMORY,
        "CDD copy bypasses the canonical allocation/PFN ledger")
require("AGXW_WDDM_LARGE_PAGE_SIZE / PAGE_SIZE" in MEMORY,
        "CDD CPU aliases are not bounded to one WDDM large page")
require("KeFlushIoBuffers(source_span.Mdl, FALSE, TRUE);" in MEMORY and
        "KeFlushIoBuffers(destination_span.Mdl, FALSE, TRUE);" in MEMORY,
        "CDD BLT lacks source/destination cache ownership boundaries")
aperture_batch = MEMORY[
    MEMORY.index("static NTSTATUS AgxwCddCopyLinearApertureLocked(") :
    MEMORY.index("static BOOLEAN AgxwCddRectInside(")
]
require("agxw_cdd_linear_plan_offsets(" in aperture_batch and
        "AgxwCddMapApertureBatchLocked(" in aperture_batch and
        "AllocationCddDestinationBatchScratch" in MEMORY and
        "AGXW_CDD_BATCH_DESTINATION_SLOT" in MEMORY and
        "MmMapLockedPagesSpecifyCache(" not in aperture_batch and
        "AgxwCddCopyRowLocked(" not in aperture_batch and
        "if (Source->Plan.cached != 0u)" in aperture_batch and
        "if (Destination->Plan.cached != 0u)" in aperture_batch and
        "AGXW_CDD_COPY_LOCK_BUDGET_US" in aperture_batch and
        "STATUS_IO_TIMEOUT" in aperture_batch,
        "fullscreen direct CDD copy is not bounded to reserved batch maps")
require("AgxwCddAllocationReadyAtOffsetLocked(" in MEMORY and
        "Adapter->AperturePagePfns[first_page + page]" in MEMORY and
        "UseResidentOffsets" in MEMORY,
        "CDD Patch executor does not preflight the exact resident PFN range")
require("AgxwExecuteCddPresentInternal(" in resident_execute and
        "DestinationApertureOffset, TRUE" in resident_execute,
        "resident CDD API does not select the explicit-offset executor")
require("AgxwMemoryCompleteFallbackReadyLocked(" in execute and
        "expected_pages != Allocation->ShadowPageCount" in MEMORY and
        "record->Allocation != Allocation" in MEMORY and
        "record->PageIndex != page_index" in MEMORY and
        "record->Page.gpu_dirty != 0u" in MEMORY and
        "record->Alias.Mdl == NULL" in MEMORY and
        "AgxwMemorySourceAliasMatches(" in MEMORY and
        "lookup_allocation != Allocation" in MEMORY and
        "lookup_page != page_index" in MEMORY,
        "virtual CDD does not preflight the complete canonical fallback ledger")
require("AgxwCddCopyFallbackRowLocked(" in execute and
        "destination_mapping = AgxwMemorySourceAliasMapLocked(" in MEMORY and
        "AgxwMemorySourceAliasUnmapLocked(" in MEMORY and
        "destination_record->Backing.CpuAddress" in MEMORY and
        "KeFlushIoBuffers(destination_record->Backing.Mdl, FALSE, TRUE);"
        in MEMORY,
        "virtual CDD does not mirror the primary into VidMm and scanout views")
linear_dispatch = execute[
    execute.index("if (source_va_route && destination_fallback") :
    execute.index("for (rect_index = 0u; rect_index < RectCount; rect_index++)",
                  execute.index("if (source_va_route && destination_fallback"))
]
require("RectCount == 1u" in linear_dispatch and
        "source_pitch == destination_pitch" in linear_dispatch and
        "source->Width == destination->Width" in linear_dispatch and
        "source->Height == destination->Height" in linear_dispatch and
        "AgxwCddCopyLinearFromGpuVaLocked(\n                Adapter, CopySource, SourceVirtualAddress, source," in
        linear_dispatch,
        "congruent valid-source CDD BLT cannot reach the linear authority helper")
require("AgxwCddCopyLinearApertureLocked(" in linear_dispatch and
        "!source_va_route && !source_fallback && !destination_fallback" in
            linear_dispatch and
        execute.index("AgxwCddCopyLinearApertureLocked(") <
            execute.index("agxw_cdd_row_map_count_add("),
        "congruent aperture CDD BLT can still fall into the row mapper")
require("AGXW_CDD_COPY_MAX_ROW_MAPS" in
            (Path(__file__).parents[1] / "core" /
             "agxw_cdd_copy.h").read_text() and
        "agxw_cdd_row_map_count_add(" in execute and
        "status = STATUS_NOT_SUPPORTED;" in execute,
        "non-congruent CDD work is not preflight-bounded before mutation")
require("AgxwCddCopyFallbackRectFromGpuVaLocked(" in MEMORY and
        "AgxwCddCopyApertureRectFromGpuVaLocked(" in MEMORY and
        "AgxwCddMapApertureDestinationBatchLocked(" in MEMORY and
        "agxw_cdd_rect_plan(" in MEMORY and
        "destination fallback\n     * mapped once across the bounding span" in execute and
        "destination_fallback\n                     ? AgxwCddCopyFallbackRectFromGpuVaLocked(" in execute and
        ": AgxwCddCopyApertureRectFromGpuVaLocked(" in execute and
        execute.index("AgxwCddCopyApertureRectFromGpuVaLocked(") <
            execute.index("agxw_cdd_row_map_count_add("),
        "GPU-VA dirty rectangles do not batch either destination class before rows")
source_batch = MEMORY[
    MEMORY.index("static SIZE_T AgxwMemorySourceAliasBatchMapLocked(") :
    MEMORY.index("static VOID AgxwMemorySourceAliasBatchUnmapLocked(")
]
source_batch_unmap = MEMORY[
    MEMORY.index("static VOID AgxwMemorySourceAliasBatchUnmapLocked(") :
    MEMORY.index("static NTSTATUS AgxwMemoryFallbackRecordsProvision(")
]
require("Batch->BackingAlias.Mdl" in source_batch and
        "AGXW_CDD_BATCH_DESTINATION_SLOT" in source_batch and
        "Batch->BackingCpuAddress = Batch->BackingMapping;" in source_batch and
        "Backing.CpuAddress !=" not in source_batch and
        "&Batch->BackingAlias, Batch->BackingMapping" in source_batch_unmap,
        "fallback batches still require contiguous backing CPU virtual addresses")
linear_helper = MEMORY[
    MEMORY.index("static NTSTATUS AgxwCddCopyLinearFromGpuVaLocked(") :
    MEMORY.index("static NTSTATUS AgxwCddFillFallbackRowLocked(")
]
require("AgxwCddSourceAliasBound(" in linear_helper and
        "AgxwCddSpanHasContent(overlay, page_chunk)" in linear_helper and
        "agxw_dma_copy_from_gpu(" in linear_helper and
        "Adapter->AllocationShadowStaging" in linear_helper and
        "if (!page_written)" in linear_helper,
        "linear CDD helper lost alias-first/UAT-fallback content authority")
require(execute.index("Validate every rectangle before changing") <
        execute.index("AgxwCddCopyFallbackRowLocked("),
        "CDD fallback can partially mutate the primary before full validation")
display_reference = MEMORY[
    MEMORY.index("NTSTATUS AgxwReferenceDisplayPhysicalPagesLocked(") :
    MEMORY.index("VOID AgxwDereferenceDisplayPhysicalPagesLocked(")
]
# The primary-into-backing copy moved into AgxwMemoryCopyPrimaryIntoFallbackBackingLocked
# so a cache-hit re-present can redo it -- the backing is what DCP scans out, so
# a copy made only at map time goes stale as soon as the application draws again.
# The invariant is unchanged: the complete-fallback branch must still validate,
# then copy, then reach the shared retention commit.
fallback_copy = MEMORY[
    MEMORY.index(
        "static NTSTATUS AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(") :
    MEMORY.index("NTSTATUS AgxwResyncDisplayFallbackBacking(")
]
require("supplied_offset == 0u" in display_reference and
        "AgxwMemoryCompleteFallbackReadyLocked(" in display_reference and
        "complete_fallback" in display_reference and
        "AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(" in display_reference and
        "goto retain;" in display_reference and
        "record->Backing.CpuAddress, source_mapping" in fallback_copy and
        "AgxwMemorySourceAliasUnmapLocked(" in fallback_copy,
        "direct scanout cannot synchronize/pin a complete fallback primary")
require(display_reference.index("AgxwMemoryCompleteFallbackReadyLocked(") <
        display_reference.index(
            "AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(") <
        display_reference.index("goto retain;"),
        "complete fallback copies the primary before validating or after retaining")
require(display_reference.index("native_count > ReferenceCapacity") <
        display_reference.index(
            "AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(") <
        display_reference.index("goto retain;"),
        "fallback primary can be mutated before the full scanout preflight")

patch = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwPatch(") :
    COMPLETION.index("static BOOLEAN AgxwCddLegacySubmitValid(")
]
execute_call = patch.index("status = AgxwExecuteCddPresentResident(")
# DIRECT_V3: a section-backed primary is scanned out of driver-owned
# complete-fallback backing that only re-reads the primary at map time and on
# flip cache-hits.  A CDD blt changes the primary WITHOUT a flip, so an
# executed present must push the bytes into the display-live backing or the
# panel keeps the map-time frame forever (0.1.325: executed=54/54 while
# SCANOUT_CONTENT byte_or=0x00).  NOT_FOUND (not fallback-scanned) is the
# only silent outcome; a real refresh failure must fail the present.
direct_refresh = patch.index("AgxwMemoryRefreshDisplayedFallback(")
require(execute_call < direct_refresh and
        "record->DestinationApertureOffset" in patch[:execute_call] and
        "refresh != STATUS_NOT_FOUND" in patch[direct_refresh:] and
        "status = refresh;" in patch[direct_refresh:] and
        patch.index("status = refresh;") <
        patch.index("status = AgxwCddPatchPublicStatus(status);"),
        "DIRECT_V3 CDD present does not refresh a fallback-scanned primary")
refresh_helper = MEMORY[
    MEMORY.index("NTSTATUS AgxwMemoryRefreshDisplayedFallback(") :
    MEMORY.index("NTSTATUS AgxwReferenceDisplayPhysicalPagesLocked(")
]
require("DisplayReferenceCount" in refresh_helper and
        "AgxwMemoryCopyPrimaryIntoFallbackBackingLocked(" in refresh_helper and
        "record->State != 2u" in refresh_helper and
        "STATUS_NOT_FOUND" in refresh_helper,
        "displayed-fallback refresh does not gate on a display-live "
        "complete ledger")
for token in (
    "PatchLocationListSubmissionStart",
    "PatchLocationListSubmissionLength",
    "AGXW_SEGMENT_APERTURE",
    "AGXW_CDD_DMA_STATE_PATCHED",
    "return STATUS_SUCCESS;",
):
    require(token in patch, f"CDD Patch contract omits {token}")

legacy = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCddLegacySubmitValid(") :
    COMPLETION.index("NTSTATUS AgxwQueryCurrentFence(")
]
require("AGXW_CDD_DMA_STATE_PATCHED" in legacy and
        "AgxwCddLegacySubmitValid(adapter, pSubmitCommand)" in legacy and
        "!valid_present" in legacy,
        "legacy submit can retire an unpatched CDD packet normally")

virtual_cdd = SUBMIT[
    SUBMIT.index("static NTSTATUS AgxwSubmitCddPresentPacket(") :
    SUBMIT.index("static BOOLEAN AgxwSubmitDrainGateAcquire(")
]
virtual_context = SUBMIT[
    SUBMIT.index("static BOOLEAN AgxwSubmitCddContextValid(") :
    SUBMIT.index("static NTSTATUS AgxwSubmitCddPresentPacket(")
]
virtual_submit = SUBMIT[
    SUBMIT.rindex("static NTSTATUS AgxwSubmitCommandVirtualInner(") :
    SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(")
]
require("Windows uses this bounded copy as a transition" in virtual_cdd and
        "execute_record = TRUE;" in virtual_cdd and
        "&record->State, AGXW_CDD_DMA_STATE_FAILED" in virtual_cdd and
        "!failure_recorded &&" in virtual_cdd and
        virtual_cdd.index("execute_record = TRUE;") <
        virtual_cdd.index("if (execute_record) {"),
        "bounded virtual CDD transition is not admitted before execution")
for token in (
    "Submit->Flags.Value == UINT32_C(0x2)",
    "Submit->DmaBufferSize == 0u",
    "Submit->DmaBufferUmdPrivateDataSize == 0u",
    "Submit->DmaBufferUmdPrivateDataSize ==\n                    sizeof(AGXW_CDD_DMA_PRIVATE)",
    "sizeof(AGXW_CDD_DMA_PRIVATE)",
    "Submit->DmaBufferSize == sizeof(AGXW_CDD_DMA_MARKER)",
    "AgxwSubmitCddPrivateRecordValid(record)",
    "AgxwExecuteCddPresent(",
    "AGXW_CDD_DMA_STATE_BUILT",
    "AGXW_CDD_DMA_STATE_FAILED",
    "AgxwCompletionEnqueueImmediateFence(",
):
    require(token in virtual_cdd,
            f"virtual CDD scheduler terminal omits {token}")
require("Context->InternalContext" in virtual_context and
        "Context->GdiContext" in virtual_context and
        "Context->Device->GdiDevice" in virtual_context and
        virtual_cdd.count("AgxwSubmitCddContextValid(Adapter, context)") == 2,
        "CDD context identity is not revalidated under DeviceLock")
require("!Submit->Flags.Present" in virtual_cdd and
        virtual_cdd.index("*Handled = FALSE;") <
        virtual_cdd.index("!Submit->Flags.Present") <
        virtual_cdd.index("*Handled = TRUE;"),
        "non-Present packets can be intercepted by the CDD path")
execute_tail = virtual_cdd[virtual_cdd.index(
    "execute_status = AgxwExecuteCddPresent(") :]
require("MmMapLockedPages" not in virtual_cdd and
        "ExAllocatePool" not in virtual_cdd and
        execute_tail.index("execute_status = AgxwExecuteCddPresent(") <
        execute_tail.index("status = AgxwCompletionEnqueueImmediateFence("),
        "virtual CDD allocates/maps or executes after scheduler retirement")
require("AgxwCopyDisplayAllocationToFrameBuffer(" not in virtual_cdd and
        "AgxwDisplayQueueFlipForBlt(" in virtual_cdd and
        "No CPU publish, ever." in virtual_cdd,
        "virtual CDD can still copy into the actively scanned framebuffer")
flip_worker = DISPLAY[
    DISPLAY.index("static VOID AgxwDisplayFlipWorker(_In_ PVOID Context)", 100) :
    DISPLAY.index("VOID AgxwQueueDisplayFlipWorker(")
]
release_pos = flip_worker.index("AgxwDisplayReleaseFlipSlot(slot);")
pending_pos = flip_worker.index(
    "DisplayBltFlipPendingAllocation", release_pos)
require(release_pos < pending_pos and
        "AgxwDisplayQueueFlipForBlt(" in flip_worker[pending_pos:],
        "queue-full CDD retry is not consumed after the worker frees a slot")
require("AgxwCompletionEnqueueImmediateFence(\n        Adapter, Submit->SubmissionFenceId, FALSE)" in virtual_cdd and
        "dropped frame, not evidence of a GPU MMU/engine fault" in virtual_cdd,
        "CPU-only CDD failure can still manufacture a GPU page-fault terminal")
require(virtual_submit.index("AgxwSubmitCddPresentPacket(") <
        virtual_submit.index("AgxwSubmitSchedulerPacket(") <
        virtual_submit.index("AgxwSubmitArgumentsValidate("),
        "CDD Present reaches the generic GPUVA validator")
cdd_dispatch = virtual_submit[
    virtual_submit.index("status = AgxwSubmitCddPresentPacket(") :
    virtual_submit.index("status = AgxwSubmitSchedulerPacket(")
]
require("return STATUS_SUCCESS;" in cdd_dispatch and
        "return STATUS_INVALID_PARAMETER;" not in cdd_dispatch and
        "if (!NT_SUCCESS(status) && adapter != NULL)" in cdd_dispatch and
        "&adapter->CompletionPoisoned" in cdd_dispatch and
        "&adapter->MailboxPoisoned" in cdd_dispatch,
        "handled CDD Present can escape with bugcheck-fatal status")


def virtual_cdd_outcome(flags: int, node: int, engine: int, dma_size: int,
                        umd_private: int, private_size: int,
                        executable_record: bool,
                        terminal_record: bool = False) -> tuple[bool, bool, bool]:
    """Return (executes, records_failure, scheduler_fault)."""
    exact_zero = (flags == 0x2 and node == 0 and engine == 0 and
                  dma_size == 0 and umd_private in (0, 1136) and
                  private_size == 1136)
    exact_record = ((flags & ~(0x2 | 0x80)) == 0 and node == 0 and
                    engine == 0 and dma_size == 32 and
                    umd_private in (0, 1136) and
                    private_size == 1136)
    if exact_zero and not executable_record:
        return False, False, False
    if exact_record:
        return False, not terminal_record, False
    return False, True, False


require(virtual_cdd_outcome(0x2, 0, 0, 0, 0, 1136, False) ==
        (False, False, False),
        "zero-length GDI rollover does not retire normally")
require(virtual_cdd_outcome(0x2, 0, 0, 0, 1136, 1136, False) ==
        (False, False, False),
        "full/full-private zero-length GDI rollover does not retire normally")
require(virtual_cdd_outcome(0x2, 0, 0, 32, 0, 1136, True) ==
        (False, True, False),
        "built CDD packet is not dropped without a scheduler fault")
require(virtual_cdd_outcome(0x2, 0, 0, 32, 1136, 1136, True) ==
        (False, True, False),
        "exact 0x460/0x460 GDI private record is not dropped safely")
require(virtual_cdd_outcome(0x82, 0, 0, 32, 0, 1136, True, True) ==
        (False, False, False),
        "patched CDD resubmission does not retire normally")
for malformed in (
    (0x2, 0, 0, 32, 0, 1136, False),
    (0x2, 0, 0, 16, 0, 1136, True),
    (0x2, 0, 0, 32, 1, 1136, True),
    (0x2, 1, 0, 32, 0, 1136, True),
):
    executes, records_failure, scheduler_fault = virtual_cdd_outcome(*malformed)
    require(not executes and records_failure and not scheduler_fault,
            f"malformed CDD packet is not a nonfault dropped frame: {malformed}")


def complete_fallback(records: list[dict], expected_pages: int) -> bool:
    """Executable fail-closed model of the source/primary ledger gate."""
    if expected_pages <= 0 or len(records) != expected_pages:
        return False
    for index, record in enumerate(records):
        if not (record.get("live") and record.get("bound") and
                record.get("owner") == "allocation" and
                record.get("index") == index and not record.get("dirty") and
                record.get("writers") == 0 and record.get("alias") and
                record.get("backing") and record.get("lookup_owner") ==
                "allocation" and record.get("lookup_index") == index and
                record.get("physical", 0) > 0):
            return False
    return True


full = [dict(live=True, bound=True, owner="allocation", index=i,
             dirty=False, writers=0, alias=True, backing=True,
             lookup_owner="allocation", lookup_index=i,
             physical=0x10000 + i * 0x4000) for i in range(4)]
require(complete_fallback(full, 4), "complete fallback ledger is refused")
require(not complete_fallback(full[:-1], 4), "partial fallback ledger is accepted")
missing = [dict(item) for item in full]
missing[2]["bound"] = False
require(not complete_fallback(missing, 4), "missing fallback page is accepted")
foreign = [dict(item) for item in full]
foreign[1]["lookup_owner"] = "foreign"
require(not complete_fallback(foreign, 4), "foreign fallback page is accepted")
overflow = [dict(item) for item in full]
overflow[3]["physical"] = 0
require(not complete_fallback(overflow, 4), "invalid/overflow physical page is accepted")

counters = [
    "CddPresentEntryCount", "CddPresentBltCount",
    "CddPresentColorFillCount", "CddPresentPacketAcceptedCount",
    "CddPresentPacketExecutedCount", "CddPresentFailureCount",
    "CddPresentLastStatus", "CddPresentDiagnosticRefreshCount",
    "CddPresentDiagnosticRefreshStatus", "CddPresentLastRejectReason",
    "CddPresentLastFlags", "CddPresentLastContextFlags",
    "CddPresentLastSourceShape", "CddPresentLastDestinationShape",
    "CddPresentLastNumSrcAllocations", "CddPresentLastNumDstAllocations",
    "CddPresentLastSubRectCount", "CddPresentLastMultipassOffset",
    "CddPresentExecuteStage", "CddPresentExecuteRawStatus",
    "CddPresentExecuteSourceState", "CddPresentExecuteDestinationState",
    "CddPresentExecuteSourceFormat", "CddPresentExecuteDestinationFormat",
    "CddPresentExecuteSourceWidth", "CddPresentExecuteSourceHeight",
    "CddPresentExecuteDestinationWidth",
    "CddPresentExecuteDestinationHeight",
    "CddPresentExecuteSourceRectWidth",
    "CddPresentExecuteSourceRectHeight",
    "CddPresentExecuteDestinationRectWidth",
    "CddPresentExecuteDestinationRectHeight",
    "CddPresentExecuteSourceResolveStatus",
    "CddPresentExecuteDestinationResolveStatus",
]
tail = HEADER[HEADER.index("struct agxw_lifecycle_state Lifecycle;") :
              HEADER.index("} AGXW_ADAPTER, *PAGXW_ADAPTER;")]
for counter in counters:
    require(f"volatile LONG {counter};" in tail,
            f"{counter} is absent from the append-only adapter tail")
require("sizeof(AGXW_ADAPTER) == 0x58220u" in HEADER,
        "adapter size gate was not updated for append-only diagnostics")

require("#define AGXW_PAGING_DIAGNOSTICS_VERSION 108u" in CONTRACT and
        "sizeof(struct agxw_paging_diagnostics) == 10120" in CONTRACT,
        "CDD execution telemetry did not advance the append-only contract")
require(CONTRACT.index("cdd_present_last_multipass_offset") <
        CONTRACT.index("reserved_v39_tail") <
        CONTRACT.index("cdd_present_execute_stage") <
        CONTRACT.index("cdd_present_execute_destination_resolve_status"),
        "CDD v40 execution telemetry is not appended after the v39 tail")
for token in (
    "AGXW_CDD_EXECUTE_STAGE_DESTINATION_METADATA",
    "AGXW_CDD_EXECUTE_STAGE_DESTINATION_RESOLVE",
    "AGXW_CDD_EXECUTE_STAGE_SOURCE_METADATA",
    "AGXW_CDD_EXECUTE_STAGE_SOURCE_RESOLVE",
    "AGXW_CDD_EXECUTE_STAGE_SOURCE_IDENTITY",
    "AGXW_CDD_EXECUTE_STAGE_FORMAT",
    "AGXW_CDD_EXECUTE_STAGE_EXTENTS",
    "AGXW_CDD_EXECUTE_STAGE_SOURCE_RECT",
    "AGXW_CDD_EXECUTE_STAGE_DESTINATION_RECT",
    "AGXW_CDD_EXECUTE_STAGE_TRANSLATED_SOURCE_RECT",
    "AGXW_CDD_EXECUTE_STAGE_COPY",
    "AGXW_CDD_EXECUTE_STAGE_COMPLETE",
    "AGXW_CDD_ALLOCATION_STATE_LAYOUT_FITS",
):
    require(token in CONTRACT and token in MEMORY,
            f"CDD executor does not publish the {token} decision")
for field in (
    "cdd_present_execute_stage",
    "cdd_present_execute_raw_status",
    "cdd_present_execute_source_state",
    "cdd_present_execute_destination_state",
    "cdd_present_execute_source_format",
    "cdd_present_execute_destination_format",
    "cdd_present_execute_source_width",
    "cdd_present_execute_destination_height",
    "cdd_present_execute_source_rect_width",
    "cdd_present_execute_destination_rect_height",
    "cdd_present_execute_source_resolve_status",
    "cdd_present_execute_destination_resolve_status",
):
    require(f"diagnostics.{field}" in CAPS,
            f"Caps omits the v40 {field} field")
    require(f"diagnostics.{field}" in PROBE or
            f"diagnostics\n                       .{field}" in PROBE,
            f"memory probe does not decode the v40 {field} field")
require('printf("CDD_EXECUTE stage=%"' in PROBE and
        "if (diagnostics.version >= 40u)" in PROBE,
        "memory probe lacks the version-gated CDD execution record")

print("cdd-present: OK (virtual resident BLT/fill + direct/diagnostic refresh)")
