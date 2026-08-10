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
    __try {
        RtlCopyMemory(Destination, Source, Size);
        Header->status = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }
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
    __try {
        header->status = status;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        /* Deliberately swallowed; see above. */
    }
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
    __try {
        RtlCopyMemory(&local, header, sizeof(local));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }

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
