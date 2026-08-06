/* SPDX-License-Identifier: MIT
 *
 * Aurora present-seam implementation.  See compat/tritonPresent.h.
 */

#include "tritonPresent.h"
#include "triton_log.h"

void
tritonPresentEnsureKernelContext(PTRITON_DEVICE pD)
{
    D3DDDICB_CREATECONTEXT cc;

    if (pD == NULL || pD->hKMContext != NULL)
        return;                         /* idempotent */
    if (pD->KTCallbacks.pfnCreateContextCb == NULL)
        return;

    /* Taken under the HCONTEXT-domain lock for the same reason the teardown
     * in the DDI layer is: the runtime requires that nothing else drive
     * pfnPresentCb on this handle while it is being created or destroyed. */
    if (pD->presentLockInit)
        EnterCriticalSection(&pD->kmCtxLock);

    if (pD->hKMContext == NULL) {       /* re-check under the lock */
        memset(&cc, 0, sizeof cc);
        /* Node 0, 3D + compute: AGX sequences VDM and CDM as sub-queues
         * inside one command queue, so the miniport reports a single node
         * (AGXW_NODE_COUNT == 1, AGXW_NODE_3D == 0 in the contract header). */
        cc.NodeOrdinal   = 0;
        cc.EngineAffinity = 0;

        if (SUCCEEDED(pD->KTCallbacks.pfnCreateContextCb(pD->hRTDevice.handle,
                                                         &cc))) {
            pD->hKMContext = cc.hContext;
            TR_LOG("present: kernel context created lazily (node 0)");
        } else {
            /* Leave hKMContext NULL: the DDI layer treats that as "present
             * unavailable, rendering still works", which is the correct
             * degradation and is why this is not fatal. */
            TR_LOG("present: pfnCreateContextCb failed; present disabled");
        }
    }

    if (pD->presentLockInit)
        LeaveCriticalSection(&pD->kmCtxLock);
}
