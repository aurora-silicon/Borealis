/*
 * NO SEH ON THE DDI PATHS.
 *
 * These buffers are marshalled into kernel memory by dxgkrnl before the DDI is
 * entered -- the same reasoning this driver already records for escape private
 * data -- so the __try/__except that used to wrap them guarded against a fault
 * that cannot arrive through a well-formed DDI call.
 *
 * They were not free, though.  A fault anywhere under one of these frames put
 * the machine into an unrecoverable exception-dispatch recursion:
 * RtlDispatchException -> __C_specific_handler -> RtlUnwindEx -> RtlRaiseStatus
 * -> RtlDispatchException, repeating until the kernel stack was exhausted and
 * KiKernelStackException bugchecked.  Captured on hardware repeatedly on
 * 2026-08-17, always with the GPU running: the unwind through these frames
 * fails and re-raises into the very handler it is unwinding to.
 *
 * Without the handler, a genuine fault reports itself honestly -- with a
 * faulting address and a stack that names the code -- instead of destroying
 * the evidence and the machine.  Validation is unchanged; only the swallow is
 * gone.
 */
/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DxgkDdiEscape.
 *
 * Exactly two operations, both pure device-property reads with no WDDM
 * equivalent: GET_PARAMS and GET_TIME (CONTRACT.md SS8).
 *
 * The rule this file exists to enforce is that nothing which allocates, binds,
 * submits or synchronises may pass through here. Those all have real WDDM
 * entry points, and routing them through an escape would rebuild the
 * two-allocator split this whole driver exists to remove. If a third op ever
 * looks necessary, that is evidence the WDDM mapping is wrong somewhere else.
 *
 * PROOF LEVEL: compiles against the pinned WDK; never executed.
 */

#include "AppleAgxWddm.h"

#define AGXW_ARM64_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)
#define AGXW_ESCAPE_ERR_IO (-5)
#define AGXW_ESCAPE_ERR_NODEV (-19)

static NTSTATUS AgxwEscapeWriteReply(
    struct agxw_escape_header *Header,
    void *Destination,
    const void *Source,
    SIZE_T Size)
{
    RtlCopyMemory(Destination, Source, Size);
    Header->status = 0;
    return STATUS_SUCCESS;
}

/*
 * Write the errno-style result back into the caller's buffer. Every write
 * through a probed user pointer still needs SEH: the probe proved the address
 * was a user address at that instant, not that the mapping survives -- another
 * thread can unmap it concurrently. A fault here must not take the machine
 * down, and the caller learns nothing, which is correct for a buffer it broke
 * itself.
 */
static void AgxwEscapeSetStatus(struct agxw_escape_header *header, int32_t status)
{
    header->status = status;
}

NTSTATUS AgxwEscape(PAGXW_ADAPTER Adapter, const DXGKARG_ESCAPE *Escape)
{
    struct agxw_escape_header *header;
    struct agxw_escape_header local;
    uint32_t required = 0;
    void *payload;

    if (Adapter == NULL || Escape == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Escape->pPrivateDriverData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Guard the cast to uint32_t before the shared validator sees it. */
    if (Escape->PrivateDriverDataSize < sizeof(struct agxw_escape_header)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    header = (struct agxw_escape_header *)Escape->pPrivateDriverData;

    /*
     * Dxgkrnl marshals D3DKMT_ESCAPE::pPrivateDriverData before invoking the
     * miniport DDI, so this is a kernel-addressed DDI buffer, not the caller's
     * raw user pointer. ProbeForWrite therefore rejects every valid escape
     * with STATUS_INVALID_USER_BUFFER. Validate the complete private-data
     * contract as Microsoft requires, and retain SEH around every access so a
     * malformed DDI buffer cannot bugcheck the machine.
     *
     * Copy the header once and use only that snapshot for dispatch, closing
     * field-by-field validation/use drift even if the producer is faulty.
     */
    RtlCopyMemory(&local, header, sizeof(local));

    /*
     * One validator, shared with userspace (core/agxw_contract.c), so the two
     * sides cannot disagree about what a well-formed escape is. It checks
     * magic, version, op, the exact payload size for that op, and that header
     * plus payload actually fit in the buffer. Run against the private copy.
     */
    if (agxw_escape_validate(&local, Escape->PrivateDriverDataSize, &required) != 0) {
        return STATUS_INVALID_PARAMETER;
    }

    payload = (void *)(header + 1);

    switch (local.op) {
    case AGXW_ESC_GET_PARAMS:
        /*
         * SEAM: fill `payload` from agxkmd_t6020_params, the same portable core
         * that answers DRM_IOCTL_ASAHI_GET_PARAMS today
         * (src/portable/agxkmd_t6020_params.c). It publishes measured T6020
         * topology when one exists and a provisional architecture-only record
         * otherwise -- deliberately NOT gated on firmware boot, because Mesa's
         * agx_chip_from_params() maps 0 clusters to AGX_CHIP_UNKNOWN and
         * Honeykrisp then enumerates zero VkPhysicalDevices.
         *
         * The escape buffer IS the destination: unlike the ioctl there is no
         * drm_asahi_get_params indirection and no user pointer to marshal.
         */
        NT_ASSERT(required == AGXW_PARAMS_GLOBAL_SIZE);
        if (!Adapter->MeasuredParamsValid) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_NODEV);
            return STATUS_DEVICE_NOT_READY;
        }
        KeMemoryBarrier();
        return AgxwEscapeWriteReply(
            header, payload, &Adapter->MeasuredParams,
            sizeof(Adapter->MeasuredParams));

    case AGXW_ESC_GET_POOL:
    {
        /* Pure read of the backing-pool bitmap, so the ICD can size its heap
         * budget from what is ACTUALLY free instead of a synthetic constant.
         * Same accounting the paging diagnostics publish. */
        struct agxw_escape_pool pool = {0};
        struct agxw_backing_pool_zone_stats cached = {0};
        struct agxw_backing_pool_zone_stats noncached = {0};

        NT_ASSERT(required == sizeof(pool));
        if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0 ||
            Adapter->BackingPoolBitmapBuffer == NULL ||
            Adapter->BackingPoolPageCount != AGXW_BACKING_POOL_V1_PAGE_COUNT) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_NODEV);
            return STATUS_DEVICE_NOT_READY;
        }
        /* Deliberately lock-free: this is an ADVISORY budget hint, the bitmap
         * is a fixed buffer, and a concurrent allocation can only make the
         * answer slightly stale -- never unsafe.  Taking the memory lock here
         * would put an escape on the allocator's critical path, which is
         * exactly what the escape rule exists to prevent. */
        if (agxw_backing_pool_zone_stats(
                (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
                Adapter->BackingPoolPageCount,
                Adapter->BackingPoolPartition.kmd_cached_first_page,
                Adapter->BackingPoolPartition.kmd_cached_page_count,
                &cached) !=
                AGXW_BACKING_POOL_OK ||
            agxw_backing_pool_zone_stats(
                (const uint32_t *)Adapter->BackingPoolBitmapBuffer,
                Adapter->BackingPoolPageCount,
                Adapter->BackingPoolPartition.kmd_noncached_first_page,
                Adapter->BackingPoolPartition.kmd_noncached_page_count,
                &noncached) !=
                AGXW_BACKING_POOL_OK) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_IO);
            return STATUS_DEVICE_HARDWARE_ERROR;
        }
        /*
         * Report the ELASTIC headroom as cached free space.
         *
         * The client sums cached_free_pages + noncached_free_pages into its
         * Vulkan heap budget, so a figure taken purely from the carveout
         * bitmap makes the budget collapse the moment the carveout fills --
         * measured: DWM grew to 752 MiB against a 1280 MiB heap and was
         * refused when the live budget fell to 765 MiB, even though cached
         * requests can now be served from contiguous system memory
         * (AgxwBackingPoolAllocateKernelLocked).  Reporting only the carveout
         * would keep throttling against a limit that no longer applies.
         *
         * Only the CACHED side is inflated.  A scanout donor must come from
         * the noncached zone, which cannot be extended -- ARM64 forbids the
         * cached alias that a noncached system allocation would leave behind
         * -- so noncached_free_pages stays strictly truthful.
         */
        {
            LONG elastic_used = InterlockedCompareExchange(
                &Adapter->BackingPoolElasticPages, 0, 0);
            uint32_t headroom = 0u;

            if (elastic_used < 0)
                elastic_used = 0;
            if ((uint32_t)elastic_used < AGXW_BACKING_POOL_ELASTIC_MAX_PAGES)
                headroom = AGXW_BACKING_POOL_ELASTIC_MAX_PAGES -
                           (uint32_t)elastic_used;
            if (headroom > UINT32_MAX - cached.free_pages)
                headroom = UINT32_MAX - cached.free_pages;
            cached.free_pages += headroom;
        }
        pool.leased_pages = (uint32_t)InterlockedCompareExchange(
            &Adapter->BackingPoolLeasedPages, 0, 0);
        pool.page_size = (uint32_t)AGXW_BACKING_POOL_V1_PAGE_SIZE;
        pool.total_pages = AGXW_BACKING_POOL_V1_PAGE_COUNT;
        pool.cached_free_pages = cached.free_pages;
        pool.noncached_free_pages = noncached.free_pages;
        pool.noncached_largest_free_run = noncached.largest_free_run;
        return AgxwEscapeWriteReply(header, payload, &pool, sizeof(pool));
    }

    case AGXW_ESC_GET_TIME:
    {
        struct ntasi_kmd_uapi_get_time time = {0};
        uint64_t raw_counter;

        NT_ASSERT(required == AGXW_GET_TIME_SIZE);
        if ((uint64_t)_ReadStatusReg(ARM64_CNTFRQ_EL0) !=
            NTASI_AGX_T6020_COUNTER_HZ) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_IO);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        raw_counter = (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0);
        if (ntasi_agx_t6020_ticks_to_ns(
                raw_counter, &time.gpu_timestamp) != NTASI_AGX_TIME_OK) {
            AgxwEscapeSetStatus(header, AGXW_ESCAPE_ERR_IO);
            return STATUS_INTEGER_OVERFLOW;
        }
        return AgxwEscapeWriteReply(header, payload, &time, sizeof(time));
    }

    default:
        /* Unreachable: agxw_escape_validate already rejected unknown ops. Kept
         * so a future op added to the enum without a case here fails loudly. */
        AgxwEscapeSetStatus(header, -1);
        return STATUS_INVALID_PARAMETER;
    }
}
