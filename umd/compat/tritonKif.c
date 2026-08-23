/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Aurora Silicon
 *
 * KIF probe implementation.  See tritonKif.h for when each entry point runs.
 *
 * WHAT THIS MEASURES, per step, and why it is the load-bearing unknown of the
 * one-device port:
 *
 *   CreatePagingQueue   Honeykrisp owns a private paging queue today
 *                       (agx_device_d3dkmt.c:2505).  On the runtime device it
 *                       must come from pfnCreatePagingQueueCb, which no code
 *                       in this project has ever called.
 *   AllocateCb, hResource=NULL
 *                       Every Honeykrisp BO (agx_device_d3dkmt.c:318) becomes
 *                       a runtime-device allocation with our pinned 32-byte
 *                       AGXW blob and NO runtime resource.  The UMD has only
 *                       ever allocated WITH a resource (tritonResource.c:829).
 *   MakeResidentCb      The exact call that failed 242/242 cross-device
 *                       (E_INVALIDARG) -- here allocation and paging queue
 *                       are same-device, so success is the port's green light.
 *   Lock2/Unlock2/InvalidateCacheCb
 *                       agx_device_d3dkmt.c:1213/:1234/:1258 equivalents.
 *   CreateSynchronizationObject2Cb (monitored fence)
 *                       Every Honeykrisp fence/syncobj (agx_sync_d3dkmt.c:116)
 *                       must be mintable on the runtime device with a CPU VA.
 *   CreateContextVirtualCb + AGXW VA_INTERLOCK private data
 *                       Same shape as agx_device_d3dkmt.c:957 (the GPU-VA
 *                       interlock context).  The present context
 *                       (tritonPresent.c:44) already proves the callback on
 *                       hardware; this proves a SECOND such context coexists.
 *   Reserve/Free/UpdateGpuVirtualAddressCb
 *                       The VM_BIND path (agx_device_d3dkmt.c:1029-1183 and
 *                       :1749).  Early mode also proves BaseAddress pinning,
 *                       which CONTRACT.md SS4.3 flags as the one VidMm datum
 *                       it wants measured.
 *   EvictCb             Unused by Honeykrisp today; measured so the bridge
 *                       table's coverage is known rather than assumed.
 *
 * NOT measured here: pfnSubmitCommandCb.  A DMA submission needs a mapped,
 * resident command buffer with a KMD-valid AGX stream; a synthetic one risks
 * tripping the submit validators for reasons unrelated to the callback path.
 * dxgkrnl funnels the callback and the thunk into the same kernel submission
 * path, so the residual risk is runtime-side bookkeeping only; stage 2's
 * first end-to-end render covers it.
 *
 * Every step logs its NTSTATUS/HRESULT; nothing here can fail CreateDevice
 * or present -- the probe swallows its own failures by design.
 */

#include "triton.h"
#include "tritonKif.h"
#include "triton_log.h"
#include "agxw_contract.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define KIF_DIR "C:\\ProgramData\\AuroraSilicon"
#define KIF_GATE_STANDARD KIF_DIR "\\kif-probe.on"
#define KIF_GATE_EARLY KIF_DIR "\\kif-probe-early.on"
#define KIF_LOG_PATH KIF_DIR "\\kif-probe.log"

#define KIF_ALLOC_BYTES 0x10000ull /* one 64 KiB WDDM page, four AGX pages */
#define KIF_FENCE_WAIT_MS 2000u

/* Probe state is once-per-process across BOTH modes: an early probe makes the
 * standard probe redundant, and re-probing per device would spam kernel
 * object churn into live processes. */
static volatile LONG kifProbeState; /* 0 = not run, 1 = running/done */

/* ------------------------------------------------------------------------ */
/* Logging: append-to-file plus TR_LOG.  The file is the primary channel     */
/* because DWM's stderr is unreachable and AURORA_TRITON_LOG may be off.     */
/* ------------------------------------------------------------------------ */

static void
kifImageName(char *out, DWORD cap)
{
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, ARRAYSIZE(path));
    const char *base = path;

    if (n == 0 || n >= ARRAYSIZE(path)) {
        lstrcpynA(out, "?", (int)cap);
        return;
    }
    for (DWORD i = 0; i < n; ++i) {
        if (path[i] == '\\' || path[i] == '/')
            base = &path[i + 1];
    }
    lstrcpynA(out, base, (int)cap);
}

static void
kifLog(const char *mode, const char *fmt, ...)
{
    char image[64];
    char body[512];
    char line[640];
    va_list args;

    va_start(args, fmt);
    int body_len = vsnprintf(body, sizeof(body), fmt, args);
    va_end(args);
    if (body_len < 0)
        return;

    kifImageName(image, sizeof(image));
    int line_len = snprintf(line, sizeof(line), "KIF %s pid=%lu img=%s %s\n",
                            mode, (unsigned long)GetCurrentProcessId(), image,
                            body);
    if (line_len < 0)
        return;
    const DWORD bytes = (DWORD)((size_t)line_len < sizeof(line) - 1
                                    ? (size_t)line_len
                                    : sizeof(line) - 1);

    TR_LOG("%.*s", (int)(bytes ? bytes - 1 : 0), line); /* strip the \n */

    if (!CreateDirectoryA(KIF_DIR, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS)
        return;
    HANDLE file = CreateFileA(KIF_LOG_PATH, FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return;
    DWORD written;
    (void)WriteFile(file, line, bytes, &written, NULL);
    CloseHandle(file);
}

/* ------------------------------------------------------------------------ */
/* Gates.  A gate file's first line, when non-empty, is a case-insensitive   */
/* process-image filter, so the early probe can be armed for one test exe    */
/* without DWM ever taking it.                                               */
/* ------------------------------------------------------------------------ */

static BOOL
kifGateOpen(const char *gate_path, BOOL empty_filter_matches_any)
{
    char filter[260];
    char image[64];
    DWORD read = 0;

    HANDLE file = CreateFileA(gate_path, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              NULL);
    if (file == INVALID_HANDLE_VALUE)
        return FALSE;
    BOOL ok = ReadFile(file, filter, sizeof(filter) - 1, &read, NULL);
    CloseHandle(file);
    if (!ok)
        read = 0;
    filter[read] = '\0';

    /* First line only, trimmed. */
    for (DWORD i = 0; i < read; ++i) {
        if (filter[i] == '\r' || filter[i] == '\n') {
            filter[i] = '\0';
            break;
        }
    }
    DWORD len = (DWORD)lstrlenA(filter);
    while (len > 0 && (filter[len - 1] == ' ' || filter[len - 1] == '\t'))
        filter[--len] = '\0';

    if (len == 0)
        return empty_filter_matches_any;

    kifImageName(image, sizeof(image));
    return lstrcmpiA(filter, image) == 0;
}

/* ------------------------------------------------------------------------ */
/* Fence waits: time-bounded CPU polls (a poll count is not a time bound).  */
/* ------------------------------------------------------------------------ */

static BOOL
kifWaitCpuFence(const char *mode, const char *what,
                volatile const UINT64 *fence_cpu, UINT64 want)
{
    if (want == 0)
        return TRUE;
    if (fence_cpu == NULL) {
        kifLog(mode, "%s: FAIL no CPU fence mapping (want=%llu)", what,
               (unsigned long long)want);
        return FALSE;
    }

    ULONGLONG start = GetTickCount64();
    for (;;) {
        UINT64 now = *fence_cpu;
        if (now >= want) {
            MemoryBarrier();
            return TRUE;
        }
        if (GetTickCount64() - start >= KIF_FENCE_WAIT_MS) {
            kifLog(mode, "%s: FAIL fence timeout current=%llu want=%llu",
                   what, (unsigned long long)now, (unsigned long long)want);
            return FALSE;
        }
        if (!SwitchToThread())
            Sleep(1);
    }
}

/* ------------------------------------------------------------------------ */
/* The probe.                                                               */
/* ------------------------------------------------------------------------ */

static void
kifRunProbe(PTRITON_DEVICE pD, const char *mode)
{
    const D3DDDI_DEVICECALLBACKS *cb = &pD->KTCallbacks;
    HANDLE hDev = pD->hRTDevice.handle;
    HRESULT hr;

    UINT ok_count = 0, fail_count = 0, skip_count = 0;
#define KIF_OK() (void)(ok_count++)
#define KIF_FAIL() (void)(fail_count++)
#define KIF_SKIP() (void)(skip_count++)

    kifLog(mode, "probe start ifVersion=0x%08x hRTDevice=%p", pD->uIfVersion,
           hDev);

    /* Step 0: which WDDM2 callbacks did the negotiated runtime provide?
     * An absent entry is itself the measurement that kills or reshapes the
     * bridge, so name every absentee. */
    struct {
        const char *name;
        const void *pfn;
    } const required[] = {
        {"AllocateCb", (const void *)cb->pfnAllocateCb},
        {"DeallocateCb", (const void *)cb->pfnDeallocateCb},
        {"Deallocate2Cb", (const void *)cb->pfnDeallocate2Cb},
        {"MakeResidentCb", (const void *)cb->pfnMakeResidentCb},
        {"EvictCb", (const void *)cb->pfnEvictCb},
        {"CreatePagingQueueCb", (const void *)cb->pfnCreatePagingQueueCb},
        {"DestroyPagingQueueCb", (const void *)cb->pfnDestroyPagingQueueCb},
        {"Lock2Cb", (const void *)cb->pfnLock2Cb},
        {"Unlock2Cb", (const void *)cb->pfnUnlock2Cb},
        {"InvalidateCacheCb", (const void *)cb->pfnInvalidateCacheCb},
        {"ReserveGpuVirtualAddressCb",
         (const void *)cb->pfnReserveGpuVirtualAddressCb},
        {"MapGpuVirtualAddressCb",
         (const void *)cb->pfnMapGpuVirtualAddressCb},
        {"FreeGpuVirtualAddressCb",
         (const void *)cb->pfnFreeGpuVirtualAddressCb},
        {"UpdateGpuVirtualAddressCb",
         (const void *)cb->pfnUpdateGpuVirtualAddressCb},
        {"CreateContextVirtualCb",
         (const void *)cb->pfnCreateContextVirtualCb},
        {"DestroyContextCb", (const void *)cb->pfnDestroyContextCb},
        {"SubmitCommandCb", (const void *)cb->pfnSubmitCommandCb},
        {"CreateSynchronizationObject2Cb",
         (const void *)cb->pfnCreateSynchronizationObject2Cb},
        {"DestroySynchronizationObjectCb",
         (const void *)cb->pfnDestroySynchronizationObjectCb},
        {"SignalSynchronizationObjectFromCpuCb",
         (const void *)cb->pfnSignalSynchronizationObjectFromCpuCb},
        {"WaitForSynchronizationObjectFromCpuCb",
         (const void *)cb->pfnWaitForSynchronizationObjectFromCpuCb},
        {"SignalSynchronizationObjectFromGpuCb",
         (const void *)cb->pfnSignalSynchronizationObjectFromGpuCb},
        {"WaitForSynchronizationObjectFromGpuCb",
         (const void *)cb->pfnWaitForSynchronizationObjectFromGpuCb},
    };
    UINT absent = 0;
    for (UINT i = 0; i < ARRAYSIZE(required); ++i) {
        if (required[i].pfn == NULL) {
            kifLog(mode, "callback ABSENT: pfn%s", required[i].name);
            absent++;
        }
    }
    kifLog(mode, "callback census: %u/%u present",
           (UINT)ARRAYSIZE(required) - absent, (UINT)ARRAYSIZE(required));
    if (cb->pfnCreatePagingQueueCb == NULL || cb->pfnAllocateCb == NULL ||
        cb->pfnMakeResidentCb == NULL) {
        kifLog(mode, "VERDICT bridge=blocked (core callbacks absent)");
        return;
    }

    /* Track created objects for teardown. */
    D3DKMT_HANDLE hPagingQueue = 0;
    D3DKMT_HANDLE hPagingFence = 0;
    volatile const UINT64 *pagingFenceCpu = NULL;
    D3DKMT_HANDLE hAllocation = 0;
    D3DKMT_HANDLE hProbeFence = 0;
    volatile const UINT64 *probeFenceCpu = NULL;
    HANDLE hProbeCtx = NULL;
    UINT64 probeFenceNext = 1;
    D3DGPU_VIRTUAL_ADDRESS reservedVa = 0;
    UINT64 reservedSize = 0;
    BOOL mapped = FALSE;

    /* -- Step 1: paging queue on the runtime device. ---------------------- */
    {
        D3DDDICB_CREATEPAGINGQUEUE pq;
        memset(&pq, 0, sizeof(pq));
        pq.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
        pq.PhysicalAdapterIndex = 0;
        hr = cb->pfnCreatePagingQueueCb(hDev, &pq);
        kifLog(mode,
               "CreatePagingQueueCb: hr=0x%08lx queue=0x%08x fence=0x%08x "
               "cpu=%p",
               (unsigned long)hr, (unsigned)pq.hPagingQueue,
               (unsigned)pq.hSyncObject, pq.FenceValueCPUVirtualAddress);
        if (FAILED(hr) || pq.hPagingQueue == 0) {
            KIF_FAIL();
            kifLog(mode, "VERDICT bridge=blocked (no paging queue)");
            return;
        }
        KIF_OK();
        hPagingQueue = pq.hPagingQueue;
        hPagingFence = pq.hSyncObject;
        pagingFenceCpu =
            (volatile const UINT64 *)pq.FenceValueCPUVirtualAddress;
    }

    /* -- Step 2: UMD-private allocation (hResource=NULL) with the pinned
     *    32-byte AGXW blob -- the exact create Honeykrisp performs. -------- */
    {
        struct agxw_alloc_private priv;
        memset(&priv, 0, sizeof(priv));
        priv.version = AGXW_ALLOC_PRIVATE_VERSION;
        priv.struct_size = sizeof(priv);
        priv.size = KIF_ALLOC_BYTES;
        priv.flags = AGXW_ALLOC_WRITEBACK;
        priv.align_log2 = AGXW_WDDM_LARGE_PAGE_BITS;
        if (agxw_alloc_private_validate(&priv, sizeof(priv)) != 0) {
            kifLog(mode, "alloc blob self-validation FAILED (probe bug)");
            KIF_FAIL();
            goto teardown;
        }

        D3DDDI_ALLOCATIONINFO2 info;
        memset(&info, 0, sizeof(info));
        info.pPrivateDriverData = &priv;
        info.PrivateDriverDataSize = sizeof(priv);

        D3DDDICB_ALLOCATE allocate;
        memset(&allocate, 0, sizeof(allocate));
        allocate.hResource = NULL; /* UMD-private: no runtime resource */
        allocate.NumAllocations = 1;
        allocate.pAllocationInfo2 = &info;
        hr = cb->pfnAllocateCb(hDev, &allocate);
        kifLog(mode,
               "AllocateCb(hResource=NULL): hr=0x%08lx allocation=0x%08x "
               "kmResource=0x%08x gpuva=0x%llx",
               (unsigned long)hr, (unsigned)info.hAllocation,
               (unsigned)allocate.hKMResource,
               (unsigned long long)info.GpuVirtualAddress);
        if (FAILED(hr) || info.hAllocation == 0) {
            KIF_FAIL();
            kifLog(mode, "VERDICT bridge=blocked (UMD-private create refused)");
            goto teardown;
        }
        KIF_OK();
        hAllocation = info.hAllocation;
    }

    /* -- Step 3: residency on the probe's own paging queue: the call that
     *    was refused 242/242 cross-device, now same-device. ---------------- */
    {
        D3DDDI_MAKERESIDENT mr;
        const D3DKMT_HANDLE list[1] = {hAllocation};
        memset(&mr, 0, sizeof(mr));
        mr.hPagingQueue = hPagingQueue;
        mr.NumAllocations = 1;
        mr.AllocationList = list;
        hr = cb->pfnMakeResidentCb(hDev, &mr);
        kifLog(mode, "MakeResidentCb: hr=0x%08lx pagingFenceValue=%llu",
               (unsigned long)hr, (unsigned long long)mr.PagingFenceValue);
        /*
         * E_PENDING IS SUCCESS HERE -- do not "fix" this back to FAILED(hr).
         *
         * MakeResident is asynchronous in WDDM2: the callback queues the
         * residency operation and returns E_PENDING (0x8000000A) together with
         * the PagingFenceValue the caller must wait for, which is exactly what
         * kifWaitCpuFence does immediately below.  E_PENDING is a FAILED()
         * HRESULT by the macro, so a plain FAILED() test reads the normal path
         * as a refusal.
         *
         * Measured 2026-08-15 on J414s: hr=0x8000000a with pagingFenceValue=
         * 7001 on a same-device allocation -- and the old test declared
         * "bridge=blocked (same-device MakeResident refused)" and skipped every
         * later measurement, i.e. it would have condemned the whole runtime-
         * device port on its single most important green light.  Honeykrisp's
         * own thunk path already treats this as success and waits
         * (agx_device_d3dkmt.c: `return agx_d3dkmt_wait_paging(ws,
         * mr.PagingFenceValue) == 0;`); it only looks different because the
         * thunk returns STATUS_PENDING, which is success-class NTSTATUS.
         *
         * A genuine cross-device refusal is E_INVALIDARG (the 242/242 case),
         * which still fails here.
         */
        if (FAILED(hr) && hr != E_PENDING) {
            KIF_FAIL();
            kifLog(mode, "VERDICT bridge=blocked (same-device MakeResident "
                         "refused hr=0x%08lx)", (unsigned long)hr);
            goto teardown;
        }
        if (!kifWaitCpuFence(mode, "MakeResident paging fence",
                             pagingFenceCpu, mr.PagingFenceValue)) {
            KIF_FAIL();
            goto teardown;
        }
        KIF_OK();

        /* Confirm the CPU-wait CALLBACK too, with an already-satisfied
         * value so it cannot block. */
        if (cb->pfnWaitForSynchronizationObjectFromCpuCb != NULL &&
            hPagingFence != 0) {
            D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait;
            const D3DKMT_HANDLE handles[1] = {hPagingFence};
            const UINT64 values[1] = {mr.PagingFenceValue};
            memset(&wait, 0, sizeof(wait));
            wait.ObjectCount = 1;
            wait.ObjectHandleArray = handles;
            wait.FenceValueArray = values;
            wait.hAsyncEvent = NULL;
            hr = cb->pfnWaitForSynchronizationObjectFromCpuCb(hDev, &wait);
            kifLog(mode, "WaitForSyncFromCpuCb(satisfied): hr=0x%08lx",
                   (unsigned long)hr);
            if (SUCCEEDED(hr))
                KIF_OK();
            else
                KIF_FAIL();
        }
    }

    /* -- Step 4: CPU map, write, publish, unmap. -------------------------- */
    {
        D3DDDICB_LOCK2 lock;
        memset(&lock, 0, sizeof(lock));
        lock.hAllocation = hAllocation;
        hr = cb->pfnLock2Cb(hDev, &lock);
        kifLog(mode, "Lock2Cb: hr=0x%08lx pData=%p", (unsigned long)hr,
               lock.pData);
        if (SUCCEEDED(hr) && lock.pData != NULL) {
            KIF_OK();
            volatile UINT64 *data = (volatile UINT64 *)lock.pData;
            data[0] = 0x4b49465052424531ull; /* "1EBRPFIK" */
            data[(KIF_ALLOC_BYTES / sizeof(UINT64)) - 1] =
                0x4b49465052424532ull;
            UINT64 readback = data[0];
            kifLog(mode, "Lock2 write/readback: 0x%016llx",
                   (unsigned long long)readback);

            if (cb->pfnInvalidateCacheCb != NULL) {
                D3DDDICB_INVALIDATECACHE inv;
                memset(&inv, 0, sizeof(inv));
                inv.hAllocation = hAllocation;
                inv.Offset = 0;
                inv.Length = (SIZE_T)KIF_ALLOC_BYTES;
                hr = cb->pfnInvalidateCacheCb(hDev, &inv);
                kifLog(mode, "InvalidateCacheCb: hr=0x%08lx",
                       (unsigned long)hr);
                if (SUCCEEDED(hr))
                    KIF_OK();
                else
                    KIF_FAIL();
            } else {
                KIF_SKIP();
            }

            D3DDDICB_UNLOCK2 unlock;
            memset(&unlock, 0, sizeof(unlock));
            unlock.hAllocation = hAllocation;
            hr = cb->pfnUnlock2Cb(hDev, &unlock);
            kifLog(mode, "Unlock2Cb: hr=0x%08lx", (unsigned long)hr);
            if (SUCCEEDED(hr))
                KIF_OK();
            else
                KIF_FAIL();
        } else {
            KIF_FAIL();
        }
    }

    /* -- Step 5: monitored fence for the VA interlock. -------------------- */
    if (cb->pfnCreateSynchronizationObject2Cb != NULL) {
        D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 fence;
        memset(&fence, 0, sizeof(fence));
        fence.Info.Type = D3DDDI_MONITORED_FENCE;
        fence.Info.MonitoredFence.InitialFenceValue = 0;
        fence.Info.MonitoredFence.EngineAffinity = 1;
        hr = cb->pfnCreateSynchronizationObject2Cb(hDev, &fence);
        kifLog(mode,
               "CreateSyncObject2Cb(monitored): hr=0x%08lx handle=0x%08x "
               "cpu=%p gpuva=0x%llx",
               (unsigned long)hr, (unsigned)fence.hSyncObject,
               fence.Info.MonitoredFence.FenceValueCPUVirtualAddress,
               (unsigned long long)
                   fence.Info.MonitoredFence.FenceValueGPUVirtualAddress);
        if (SUCCEEDED(hr) && fence.hSyncObject != 0) {
            KIF_OK();
            hProbeFence = fence.hSyncObject;
            probeFenceCpu =
                (volatile const UINT64 *)
                    fence.Info.MonitoredFence.FenceValueCPUVirtualAddress;
        } else {
            KIF_FAIL();
        }
    } else {
        KIF_SKIP();
    }

    /* -- Step 6: a second VA_INTERLOCK context beside the present one. ---- */
    if (cb->pfnCreateContextVirtualCb != NULL) {
        struct agxw_context_private priv;
        memset(&priv, 0, sizeof(priv));
        priv.version = AGXW_CONTEXT_PRIVATE_VERSION;
        priv.struct_size = sizeof(priv);
        priv.priority = AGXW_PRIORITY_MEDIUM;
        priv.flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK;
        priv.usc_exec_base = AGXW_VM_USER_START;
        if (agxw_context_private_validate(&priv, sizeof(priv), 0, 0) != 0) {
            kifLog(mode, "context blob self-validation FAILED (probe bug)");
            KIF_FAIL();
        } else {
            D3DDDICB_CREATECONTEXTVIRTUAL cc;
            memset(&cc, 0, sizeof(cc));
            cc.NodeOrdinal = 0;
            cc.EngineAffinity = 1;
            cc.pPrivateDriverData = &priv;
            cc.PrivateDriverDataSize = sizeof(priv);
            hr = cb->pfnCreateContextVirtualCb(hDev, &cc);
            kifLog(mode, "CreateContextVirtualCb(VA_INTERLOCK): hr=0x%08lx "
                         "context=%p",
                   (unsigned long)hr, cc.hContext);
            if (SUCCEEDED(hr) && cc.hContext != NULL) {
                KIF_OK();
                hProbeCtx = cc.hContext;
            } else {
                KIF_FAIL();
            }
        }
    } else {
        KIF_SKIP();
    }

    /* -- Step 7: GPU VA: range-reserve, free, PINNED re-reserve, map,
     *    unmap, free.  Standard mode runs while Honeykrisp holds the process
     *    VA lease, so a refusal of the range reserve is EXPECTED there and
     *    is labeled as such rather than counted as a bridge failure. ------- */
    if (cb->pfnReserveGpuVirtualAddressCb == NULL ||
        cb->pfnFreeGpuVirtualAddressCb == NULL ||
        cb->pfnUpdateGpuVirtualAddressCb == NULL) {
        kifLog(mode, "VA phase SKIPPED (callbacks absent)");
        KIF_SKIP();
    } else {
        D3DDDI_RESERVEGPUVIRTUALADDRESS reserve;
        memset(&reserve, 0, sizeof(reserve));
        reserve.hPagingQueue = hPagingQueue;
        reserve.BaseAddress = 0;
        reserve.MinimumAddress = 0x10000ull;
        reserve.MaximumAddress = AGXW_VM_KERNEL_CARVEOUT_BASE;
        reserve.Size = KIF_ALLOC_BYTES;
        reserve.ReservationType = D3DDDIGPUVIRTUALADDRESS_RESERVE_NO_ACCESS;
        hr = cb->pfnReserveGpuVirtualAddressCb(hDev, &reserve);
        kifLog(mode,
               "ReserveGpuVaCb(range): hr=0x%08lx va=0x%llx pagingFence=%llu",
               (unsigned long)hr, (unsigned long long)reserve.VirtualAddress,
               (unsigned long long)reserve.PagingFenceValue);
        if (FAILED(hr)) {
            kifLog(mode, "VA phase: range reserve refused -- EXPECTED when "
                         "Honeykrisp's process VA lease is live; early mode "
                         "must not see this");
            KIF_SKIP();
        } else if (!kifWaitCpuFence(mode, "reserve paging fence",
                                    pagingFenceCpu,
                                    reserve.PagingFenceValue)) {
            reservedVa = reserve.VirtualAddress;
            reservedSize = reserve.Size;
            KIF_FAIL();
        } else {
            KIF_OK();
            D3DGPU_VIRTUAL_ADDRESS va0 = reserve.VirtualAddress;

            /* Free, then demand EXACTLY the same base back: the pinning
             * semantics Honeykrisp's fixed layout depends on
             * (CONTRACT.md SS4.3). */
            D3DDDICB_FREEGPUVIRTUALADDRESS freeVa;
            memset(&freeVa, 0, sizeof(freeVa));
            freeVa.BaseAddress = va0;
            freeVa.Size = KIF_ALLOC_BYTES;
            hr = cb->pfnFreeGpuVirtualAddressCb(hDev, &freeVa);
            kifLog(mode, "FreeGpuVaCb: hr=0x%08lx", (unsigned long)hr);

            memset(&reserve, 0, sizeof(reserve));
            reserve.hPagingQueue = hPagingQueue;
            reserve.BaseAddress = va0;
            reserve.MinimumAddress = va0;
            reserve.MaximumAddress = va0 + KIF_ALLOC_BYTES;
            reserve.Size = KIF_ALLOC_BYTES;
            reserve.ReservationType =
                D3DDDIGPUVIRTUALADDRESS_RESERVE_NO_ACCESS;
            hr = cb->pfnReserveGpuVirtualAddressCb(hDev, &reserve);
            BOOL pinned = SUCCEEDED(hr) && reserve.VirtualAddress == va0;
            kifLog(mode,
                   "ReserveGpuVaCb(pinned 0x%llx): hr=0x%08lx va=0x%llx "
                   "pinned=%s",
                   (unsigned long long)va0, (unsigned long)hr,
                   (unsigned long long)reserve.VirtualAddress,
                   pinned ? "YES" : "NO");
            if (!pinned) {
                KIF_FAIL();
                if (SUCCEEDED(hr)) {
                    reservedVa = reserve.VirtualAddress;
                    reservedSize = reserve.Size;
                }
            } else if (!kifWaitCpuFence(mode, "pinned reserve paging fence",
                                        pagingFenceCpu,
                                        reserve.PagingFenceValue)) {
                reservedVa = va0;
                reservedSize = KIF_ALLOC_BYTES;
                KIF_FAIL();
            } else {
                KIF_OK();
                reservedVa = va0;
                reservedSize = KIF_ALLOC_BYTES;

                /* Map the probe allocation at the pinned VA through the
                 * interlock context -- the VM_BIND path. */
                if (hProbeCtx != NULL && hProbeFence != 0) {
                    D3DDDI_UPDATEGPUVIRTUALADDRESS_OPERATION op;
                    memset(&op, 0, sizeof(op));
                    op.OperationType =
                        D3DDDI_UPDATEGPUVIRTUALADDRESS_MAP_PROTECT;
                    op.MapProtect.BaseAddress = va0;
                    op.MapProtect.SizeInBytes = KIF_ALLOC_BYTES;
                    op.MapProtect.hAllocation = hAllocation;
                    op.MapProtect.AllocationOffsetInBytes = 0;
                    op.MapProtect.AllocationSizeInBytes = KIF_ALLOC_BYTES;
                    op.MapProtect.Protection.Write = 1;
                    op.MapProtect.DriverProtection = 0;

                    D3DDDICB_UPDATEGPUVIRTUALADDRESS update;
                    memset(&update, 0, sizeof(update));
                    update.hContext = hProbeCtx;
                    update.hFenceObject = hProbeFence;
                    update.NumOperations = 1;
                    update.Operations = &op;
                    update.FenceValue = probeFenceNext;
                    update.Flags.DoNotWait = 1;
                    hr = cb->pfnUpdateGpuVirtualAddressCb(hDev, &update);
                    kifLog(mode,
                           "UpdateGpuVaCb(map 0x%llx): hr=0x%08lx fence=%llu",
                           (unsigned long long)va0, (unsigned long)hr,
                           (unsigned long long)probeFenceNext);
                    if (SUCCEEDED(hr) &&
                        kifWaitCpuFence(mode, "map fence", probeFenceCpu,
                                        probeFenceNext)) {
                        KIF_OK();
                        mapped = TRUE;
                        probeFenceNext++;
                    } else {
                        KIF_FAIL();
                    }
                } else {
                    kifLog(mode, "UpdateGpuVa map SKIPPED (no context/fence)");
                    KIF_SKIP();
                }
            }
        }
    }

teardown:
    /* Teardown, best-effort, inverse order, every status logged. */
    if (mapped && hProbeCtx != NULL && hProbeFence != 0 &&
        cb->pfnUpdateGpuVirtualAddressCb != NULL) {
        D3DDDI_UPDATEGPUVIRTUALADDRESS_OPERATION op;
        memset(&op, 0, sizeof(op));
        op.OperationType = D3DDDI_UPDATEGPUVIRTUALADDRESS_UNMAP;
        op.Unmap.BaseAddress = reservedVa;
        op.Unmap.SizeInBytes = KIF_ALLOC_BYTES;
        op.Unmap.Protection.NoAccess = 1;

        D3DDDICB_UPDATEGPUVIRTUALADDRESS update;
        memset(&update, 0, sizeof(update));
        update.hContext = hProbeCtx;
        update.hFenceObject = hProbeFence;
        update.NumOperations = 1;
        update.Operations = &op;
        update.FenceValue = probeFenceNext;
        update.Flags.DoNotWait = 1;
        hr = cb->pfnUpdateGpuVirtualAddressCb(hDev, &update);
        kifLog(mode, "UpdateGpuVaCb(unmap): hr=0x%08lx", (unsigned long)hr);
        if (SUCCEEDED(hr))
            (void)kifWaitCpuFence(mode, "unmap fence", probeFenceCpu,
                                  probeFenceNext);
    }
    if (reservedVa != 0 && cb->pfnFreeGpuVirtualAddressCb != NULL) {
        D3DDDICB_FREEGPUVIRTUALADDRESS freeVa;
        memset(&freeVa, 0, sizeof(freeVa));
        freeVa.BaseAddress = reservedVa;
        freeVa.Size = reservedSize;
        hr = cb->pfnFreeGpuVirtualAddressCb(hDev, &freeVa);
        kifLog(mode, "teardown FreeGpuVaCb(0x%llx): hr=0x%08lx",
               (unsigned long long)reservedVa, (unsigned long)hr);
    }
    if (hAllocation != 0 && cb->pfnEvictCb != NULL) {
        /* Optional coverage: unused by Honeykrisp today, measured so bridge
         * coverage is a fact rather than a guess. */
        D3DDDICB_EVICT evict;
        const D3DKMT_HANDLE list[1] = {hAllocation};
        memset(&evict, 0, sizeof(evict));
        evict.NumAllocations = 1;
        evict.AllocationList = list;
        hr = cb->pfnEvictCb(hDev, &evict);
        kifLog(mode, "EvictCb: hr=0x%08lx bytesToTrim=%llu",
               (unsigned long)hr, (unsigned long long)evict.NumBytesToTrim);
    }
    if (hProbeCtx != NULL && cb->pfnDestroyContextCb != NULL) {
        D3DDDICB_DESTROYCONTEXT dc;
        memset(&dc, 0, sizeof(dc));
        dc.hContext = hProbeCtx;
        hr = cb->pfnDestroyContextCb(hDev, &dc);
        kifLog(mode, "teardown DestroyContextCb: hr=0x%08lx",
               (unsigned long)hr);
    }
    if (hProbeFence != 0 && cb->pfnDestroySynchronizationObjectCb != NULL) {
        D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT ds;
        memset(&ds, 0, sizeof(ds));
        ds.hSyncObject = hProbeFence;
        hr = cb->pfnDestroySynchronizationObjectCb(hDev, &ds);
        kifLog(mode, "teardown DestroySyncObjectCb: hr=0x%08lx",
               (unsigned long)hr);
    }
    if (hAllocation != 0) {
        if (cb->pfnDeallocate2Cb != NULL) {
            D3DDDICB_DEALLOCATE2 dealloc;
            const D3DKMT_HANDLE list[1] = {hAllocation};
            memset(&dealloc, 0, sizeof(dealloc));
            dealloc.hResource = NULL;
            dealloc.NumAllocations = 1;
            dealloc.HandleList = list;
            hr = cb->pfnDeallocate2Cb(hDev, &dealloc);
            kifLog(mode, "teardown Deallocate2Cb: hr=0x%08lx",
                   (unsigned long)hr);
        } else if (cb->pfnDeallocateCb != NULL) {
            D3DDDICB_DEALLOCATE dealloc;
            const D3DKMT_HANDLE list[1] = {hAllocation};
            memset(&dealloc, 0, sizeof(dealloc));
            dealloc.hResource = NULL;
            dealloc.NumAllocations = 1;
            dealloc.HandleList = list;
            hr = cb->pfnDeallocateCb(hDev, &dealloc);
            kifLog(mode, "teardown DeallocateCb: hr=0x%08lx",
                   (unsigned long)hr);
        }
    }
    if (hPagingQueue != 0 && cb->pfnDestroyPagingQueueCb != NULL) {
        D3DDDI_DESTROYPAGINGQUEUE dpq;
        memset(&dpq, 0, sizeof(dpq));
        dpq.hPagingQueue = hPagingQueue;
        hr = cb->pfnDestroyPagingQueueCb(hDev, &dpq);
        kifLog(mode, "teardown DestroyPagingQueueCb: hr=0x%08lx",
               (unsigned long)hr);
    }

    kifLog(mode, "VERDICT ok=%u fail=%u skip=%u bridge=%s", ok_count,
           fail_count, skip_count,
           fail_count == 0 ? (skip_count == 0 ? "viable" : "viable-partial")
                           : "gaps-measured");
#undef KIF_OK
#undef KIF_FAIL
#undef KIF_SKIP
}

/* ------------------------------------------------------------------------ */
/* Entry points.                                                            */
/* ------------------------------------------------------------------------ */

void
tritonKifMaybeProbeEarly(struct TRITON_DEVICE *pD)
{
    if (pD == NULL)
        return;
    /* Empty filter must NOT match any process here: an early probe inside
     * DWM's CreateDevice is exactly the adapter-reject hazard tritonDDI.c
     * documents.  The gate file must name the test image. */
    if (!kifGateOpen(KIF_GATE_EARLY, FALSE))
        return;
    if (InterlockedCompareExchange(&kifProbeState, 1, 0) != 0)
        return;
    kifRunProbe(pD, "early");
}

void
tritonKifMaybeProbeStandard(struct TRITON_DEVICE *pD)
{
    if (pD == NULL)
        return;
    if (!kifGateOpen(KIF_GATE_STANDARD, TRUE))
        return;
    if (InterlockedCompareExchange(&kifProbeState, 1, 0) != 0)
        return;
    kifRunProbe(pD, "standard");
}
