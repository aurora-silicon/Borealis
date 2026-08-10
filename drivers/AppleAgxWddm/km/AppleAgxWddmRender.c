/* SPDX-License-Identifier: MIT */
/*
 * Classic WDDM Render/Present compatibility boundaries.
 *
 * Honeykrisp's WDDM 2 path submits GPU-VA DMA buffers directly through
 * D3DKMTSubmitCommand -> DxgkDdiSubmitCommandVirtual.  DxgkDdiRender remains
 * useful for a conventional UMD: like UTM's working miniport, it performs a
 * bounded command-to-DMA translation and no hardware mutation.  The later
 * SubmitCommandVirtual path owns all queue, firmware, and scheduler state.
 *
 * Present uses the WDDM redirected-present ownership model.  The UMD renders
 * through an NT-shared Honeykrisp image that aliases this exact dxgkrnl
 * allocation, so no KMD copy command is required: DWM consumes the shared
 * allocation after the scheduler retires the empty Present packet.
 */

#include "AppleAgxWddm.h"

#include "agxw_render.h"
#include "agxw_submit.h"

#define AGXW_RENDER_PREFLIGHT_TAG 'PRGA'

static NTSTATUS AgxwRenderContextReady(_In_ HANDLE hContext)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    PAGXW_ADAPTER adapter;
    AGXW_SUBMIT_CONTEXT_VIEW view;
    NTSTATUS status;

    if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter == NULL || context->SystemContext ||
        context->InternalContext)
        return STATUS_INVALID_PARAMETER;
    adapter = context->Adapter;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    status = AgxwResolveSubmitContextLocked(hContext, adapter, &view);
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return NT_SUCCESS(status) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

_Use_decl_annotations_
NTSTATUS AgxwRender(HANDLE hContext, DXGKARG_RENDER *pRender)
{
    struct agxw_submit_preflight *preflight = NULL;
    struct agxw_render_build_result built;
    struct agxw_submit_private private_record;
    NTSTATUS status;
    int result;

    if (pRender == NULL || pRender->pCommand == NULL ||
        pRender->pDmaBuffer == NULL ||
        pRender->pDmaBufferPrivateData == NULL ||
        pRender->CommandLength == 0u ||
        pRender->CommandLength > AGXW_MAX_CMDBUF_BYTES ||
        pRender->MultipassOffset != 0u ||
        pRender->AllocationListSize != 0u ||
        pRender->PatchLocationListInSize != 0u ||
        pRender->PatchLocationListOutSize != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    status = AgxwRenderContextReady(hContext);
    if (!NT_SUCCESS(status))
        return status;
    if (pRender->DmaSize <
        sizeof(struct agxw_dma_header) + pRender->CommandLength) {
        pRender->MultipassOffset = 0u;
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    if (pRender->DmaBufferPrivateDataSize < sizeof(private_record))
        return STATUS_INVALID_PARAMETER;

    preflight = (struct agxw_submit_preflight *)ExAllocatePool2(
        POOL_FLAG_PAGED, sizeof(*preflight), AGXW_RENDER_PREFLIGHT_TAG);
    if (preflight == NULL)
        return STATUS_NO_MEMORY;
    RtlZeroMemory(&private_record, sizeof(private_record));
    private_record.version = AGXW_SUBMIT_PRIVATE_VERSION;
    private_record.struct_size = (uint32_t)sizeof(private_record);

    __try {
        result = agxw_submit_preflight_build(
            (const uint8_t *)pRender->pCommand, pRender->CommandLength,
            &private_record, (uint32_t)sizeof(private_record), false, false,
            preflight);
        if (result != AGXW_SUBMIT_OK) {
            status = STATUS_INVALID_USER_BUFFER;
        } else {
            result = agxw_render_build(
                pRender->pCommand, pRender->CommandLength,
                pRender->pDmaBuffer, pRender->DmaSize,
                pRender->pDmaBufferPrivateData,
                pRender->DmaBufferPrivateDataSize, &built);
            if (result == AGXW_RENDER_BUILD_OK) {
                pRender->pDmaBuffer =
                    (uint8_t *)pRender->pDmaBuffer + built.dma_bytes;
                pRender->pDmaBufferPrivateData =
                    (uint8_t *)pRender->pDmaBufferPrivateData +
                    built.private_bytes;
                status = STATUS_SUCCESS;
            } else if (result == AGXW_RENDER_BUILD_ERR_DMA_SPACE) {
                pRender->MultipassOffset = 0u;
                status = STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
            } else {
                status = STATUS_INVALID_PARAMETER;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = STATUS_INVALID_USER_BUFFER;
    }
    RtlSecureZeroMemory(preflight, sizeof(*preflight));
    ExFreePoolWithTag(preflight, AGXW_RENDER_PREFLIGHT_TAG);
    return status;
}

_Use_decl_annotations_
NTSTATUS AgxwPresent(HANDLE hContext, DXGKARG_PRESENT *pPresent)
{
    PAGXW_CONTEXT context = (PAGXW_CONTEXT)hContext;
    PAGXW_ADAPTER adapter;
    struct agxw_context_slot slot;
    struct agxw_allocation_plan source_plan;
    HANDLE source_allocation;
    BOOLEAN ready = FALSE;

    if (context == NULL || context->Magic != AGXW_CONTEXT_MAGIC ||
        context->Adapter == NULL || context->SystemContext ||
        context->InternalContext ||
        pPresent == NULL || pPresent->pAllocationList == NULL ||
        (!pPresent->Flags.Flip && !pPresent->Flags.RedirectedFlip) ||
        (pPresent->Flags.Value & ~(UINT32_C(0x0000200c))) != 0u)
        return STATUS_INVALID_PARAMETER;
    adapter = context->Adapter;
    source_allocation =
        pPresent->pAllocationList[DXGK_PRESENT_SOURCE_INDEX]
            .hDeviceSpecificAllocation;
    if (source_allocation == NULL)
        return STATUS_INVALID_PARAMETER;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    if (context->Magic == AGXW_CONTEXT_MAGIC &&
        context->Adapter == adapter && context->Device != NULL &&
        context->Device->Magic == AGXW_DEVICE_MAGIC &&
        context->Device->Adapter == adapter &&
        !context->Device->SystemDevice && context->ContextId != 0u &&
        context->Generation != 0u && !adapter->Stopping &&
        adapter->Started && adapter->HardwarePrepared &&
        adapter->FirmwareBooted &&
        InterlockedCompareExchange(&adapter->PagingPoisoned, 0, 0) == 0 &&
        agxw_context_lookup(&adapter->ContextTable, context->ContextId,
                            context->Generation, &slot) ==
            AGXW_CONTEXT_OK &&
        slot.description.vm_id == context->Device->VmId &&
        slot.description.private_flags ==
            AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK &&
        AgxwGetAllocationPagingPlan(
            adapter, source_allocation, &source_plan) &&
        source_plan.shareable != 0u) {
        ready = TRUE;
    }
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!ready)
        return STATUS_GRAPHICS_CANNOTCOLORCONVERT;

    /* DMA buffers are recycled. This packet is intentionally empty, so erase
     * its private area instead of letting SubmitCommand observe stale state
     * from an older Render packet. */
    if (pPresent->pDmaBufferPrivateData != NULL &&
        pPresent->DmaBufferPrivateDataSize != 0u) {
        RtlZeroMemory(pPresent->pDmaBufferPrivateData,
                      pPresent->DmaBufferPrivateDataSize);
    }
    return STATUS_SUCCESS;
}
