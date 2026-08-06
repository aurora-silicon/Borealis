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
     * PROBE FIRST. THIS IS A USER/KERNEL SECURITY BOUNDARY.
     *
     * D3DKMTEscape is reachable from any process with a handle to this adapter,
     * and pPrivateDriverData is that process's pointer. Two things follow, and
     * the second is the one that gets missed:
     *
     *   1. The buffer may be unmapped or read-only -> SEH.
     *   2. SEH IS NOT ENOUGH. A caller can pass a KERNEL address, which is
     *      mapped, so no exception is raised and the writes below would modify
     *      kernel memory on the caller's behalf. ProbeForWrite is what rejects
     *      that, and it is mandatory rather than defensive. The virtio-gpu
     *      miniport shipped an escape without it
     *      (reference-utm-neptune-kmd 9e401e94).
     *
     * We probe for WRITE because the handler writes `status` back even on the
     * failure paths; ProbeForWrite implies readability.
     *
     * The header is then copied to a local before validation, so a second
     * thread cannot mutate the fields between the check and their use --
     * validating in place would be a TOCTOU on every field.
     */
    __try {
        ProbeForWrite(Escape->pPrivateDriverData, Escape->PrivateDriverDataSize,
                      __alignof(struct agxw_escape_header));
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

    switch (header->op) {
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
        AGXW_UNUSED(payload);
        AgxwEscapeSetStatus(header, -1); /* -EPERM until the params core is wired */
        return STATUS_NOT_IMPLEMENTED;

    case AGXW_ESC_GET_TIME:
        /* SEAM: CNTPCT_EL0 / CNTFRQ_EL0 read, as ioctl_params.c does. The
         * existing build gate disassembles ioctl_params.obj and fails if those
         * register reads are absent. */
        NT_ASSERT(required == AGXW_GET_TIME_SIZE);
        AgxwEscapeSetStatus(header, -1);
        return STATUS_NOT_IMPLEMENTED;

    default:
        /* Unreachable: agxw_escape_validate already rejected unknown ops. Kept
         * so a future op added to the enum without a case here fails loudly. */
        AgxwEscapeSetStatus(header, -1);
        return STATUS_INVALID_PARAMETER;
    }
}
