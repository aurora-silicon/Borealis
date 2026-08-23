/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * Aurora present-seam implementation.  See compat/tritonPresent.h.
 */

#include "tritonPresent.h"
#include "tritonKif.h"
#include "triton_log.h"
#include "agxw_contract.h"

void
tritonPresentEnsureKernelContext(PTRITON_DEVICE pD)
{
    D3DDDICB_CREATECONTEXTVIRTUAL cc;
    struct agxw_context_private private_data;

    if (pD == NULL || pD->hKMContext != NULL)
        return;                         /* idempotent */
    if (pD->KTCallbacks.pfnCreateContextVirtualCb == NULL)
        return;

    /* Taken under the HCONTEXT-domain lock for the same reason the teardown
     * in the DDI layer is: the runtime requires that nothing else drive
     * pfnPresentCb on this handle while it is being created or destroyed. */
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->kmCtxLock);

    if (pD->hKMContext == NULL) {       /* re-check under the lock */
        memset(&cc, 0, sizeof cc);
        memset(&private_data, 0, sizeof(private_data));
        private_data.version = AGXW_CONTEXT_PRIVATE_VERSION;
        private_data.struct_size = sizeof(private_data);
        private_data.priority = AGXW_PRIORITY_MEDIUM;
        private_data.flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK;
        private_data.usc_exec_base = AGXW_VM_USER_START;
        /* Present itself has no AGX command queue.  A VM-only virtual context
         * supplies the scheduler HCONTEXT without allocating another firmware
         * WorkQueue or pretending the empty flip packet executes GPU work. */
        cc.NodeOrdinal = 0u;
        cc.EngineAffinity = 1u;
        cc.pPrivateDriverData = &private_data;
        cc.PrivateDriverDataSize = sizeof(private_data);

        if (SUCCEEDED(pD->KTCallbacks.pfnCreateContextVirtualCb(
                          pD->hRTDevice.handle, &cc))) {
            pD->hKMContext = cc.hContext;
            TR_LOG("present: VM-only kernel context created lazily (node 0)");
        } else {
            /* Leave hKMContext NULL: the DDI layer treats that as "present
             * unavailable, rendering still works", which is the correct
             * degradation and is why this is not fatal. */
            TR_LOG("present: pfnCreateContextCb failed; present disabled");
        }
    }

    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->kmCtxLock);

    /* KIF probe, STANDARD mode: this call site is proven safe for kernel-
     * object creation on hardware (the present context above), runs once per
     * process, and only when the kif-probe.on gate file exists.  Outside the
     * kmCtxLock: the probe touches none of the present state. */
    tritonKifMaybeProbeStandard(pD);
}
