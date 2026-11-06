/* SPDX-License-Identifier: MIT */
#ifndef APPLE_AGX_WDDM_H
#define APPLE_AGX_WDDM_H

/*
 * AppleAgxWddm -- WDDM render miniport for the Apple AGX GPU (G14S / T6020).
 *
 * This is the dxgkrnl-facing front end. It owns no GPU hardware logic of its
 * own: every hardware decision is delegated to the portable cores under
 * drivers/AppleAgxGpu/cores/, which are already OS-independent and host-tested.
 * See ../README.md for the architecture decision and ../CONTRACT.md for the
 * kernel<->userspace ABI.
 *
 * PROOF LEVEL: nothing in this directory has ever been loaded by dxgkrnl.
 * Entry points that are not implemented return STATUS_NOT_IMPLEMENTED rather
 * than succeeding silently -- a miniport that lies to dxgkrnl corrupts the
 * desktop, and there is no third option that is honest.
 */

#include <ntddk.h>
#include <dispmprt.h>

#include "agxw_contract.h"
#include "agxw_startmode.h"

#define AGXW_POOL_TAG 'WXGA' /* "AGXW" */

/* The SDK's UNREFERENCED_PARAMETER expands to a bare `(P)`, which trips
 * -Wunused-value under clang-cl at /W4 /WX when it appears inside a macro
 * expansion. `(void)(P)` is the form clang accepts everywhere. */
#define AGXW_UNUSED(P) ((void)(P))

/* Reported through DXGK_DRIVERCAPS. See ../README.md SS3 for why WDDM 2.0 is
 * the capability level even though the struct is compiled at the header's
 * default interface version. */
/* MEASURED d3dkmddi.h:2386-2404: the WDDM 2.0 enumerator is spelled
 * DXGKDDI_WDDMv2 (0x2000) -- there is no DXGKDDI_WDDMv2_0. Every later one
 * gains a minor (DXGKDDI_WDDMv2_1 = 0x2100 ...), which makes 2.0 the odd one
 * out and is an easy way to fail to compile. */
#define AGXW_REPORTED_WDDM_VERSION DXGKDDI_WDDMv2

/*
 * Adapter context. One per physical adapter, allocated by DxgkDdiAddDevice and
 * handed back to dxgkrnl as the opaque MiniportDeviceContext.
 */
typedef struct _AGXW_ADAPTER {
    /* --- dxgkrnl linkage --- */
    DEVICE_OBJECT *PhysicalDeviceObject;
    DXGKRNL_INTERFACE DxgkInterface;
    /* Bytes actually copied from dxgkrnl's DXGKRNL_INTERFACE. It may be
     * SMALLER than sizeof(DXGKRNL_INTERFACE) -- dxgkrnl need not hand back the
     * version we compiled against. Any callback past this offset is absent and
     * must not be called. See AgxwStartDevice. */
    ULONG DxgkInterfaceSize;
    DXGK_START_INFO DxgkStartInfo;

    /* --- lifecycle --- */
    enum agxw_start_mode StartMode;
    struct agxw_start_policy StartPolicy;
    struct agxw_probe_result Probe;
    BOOLEAN Started;
    BOOLEAN HardwarePrepared;
    BOOLEAN FirmwareBooted;

    /* --- identity, published through KMTQAITYPE_UMDRIVERPRIVATE --- */
    struct agxw_adapter_identity Identity;

    /*
     * --- seams into drivers/AppleAgxGpu ---
     *
     * These are the fields that will hold the existing cores' state once the
     * hardware layer is lifted across. They are declared here, unpopulated, so
     * the shape of the port is visible and reviewable before any of it moves.
     *
     * Every one of these is a core that is already written, already
     * OS-independent, and already host-tested in its own cores/<seam>/ tree:
     *
     *   ResourceContract  <- agx-resource-core        (_CRS role validation)
     *   Pmgr              <- apple-pmgr-core          (GPX/AFR/GFX power)
     *   RtkitTransport    <- agx-rtkit-transport-core (ASC mailbox)
     *   InitData          <- agx-initdata-core        (firmware handoff graph)
     *   Uat               <- agx-uat-core             (3-level 16 KiB page tables)
     *   HeapSet           <- agx-cmdstream-core       (kernel heaps)
     *   SyncStore         <- kmd-syncobj-core         (timeline fences)
     *   Recovery          <- agx-recovery-core        (fault/timeout halt-resume)
     *   StartGuard        <- agx-start-guard-core     (crash-once-then-refuse)
     *
     * Deliberately typed as void* in the skeleton: pulling the real headers in
     * now would make this file fail to compile without the whole port, and a
     * skeleton that cannot be built is not a skeleton. The port replaces each
     * void* with its real type one seam at a time.
     */
    void *ResourceContract;
    void *Pmgr;
    void *RtkitTransport;
    void *InitData;
    void *Uat;
    void *HeapSet;
    void *SyncStore;
    void *Recovery;
    void *StartGuard;

    /* --- memory manager state --- */
    SIZE_T ApertureSegmentSize;

    /* --- interrupt --- */
    ULONG InterruptMessageNumber;
} AGXW_ADAPTER, *PAGXW_ADAPTER;

enum agxw_start_mode AgxwReadStartMode(_In_ DEVICE_OBJECT *PhysicalDeviceObject);
VOID AgxwWriteProbeResult(_In_ DEVICE_OBJECT *PhysicalDeviceObject,
                          _In_ const struct agxw_probe_result *Result);

/* Escape handling lives in its own file so the two supported operations stay
 * visibly separate from the DDI table. */
NTSTATUS AgxwEscape(_In_ PAGXW_ADAPTER Adapter,
                    _In_ CONST DXGKARG_ESCAPE *Escape);

/* Adapter capability reporting: DXGK_DRIVERCAPS, DXGK_GPUMMUCAPS,
 * DXGK_PAGE_TABLE_LEVEL_DESC, DXGK_QUERYSEGMENTOUT3 and the identity blob. */
NTSTATUS AgxwQueryAdapterInfo(_In_ PAGXW_ADAPTER Adapter,
                              _In_ CONST DXGKARG_QUERYADAPTERINFO *Query);

NTSTATUS AgxwBuildPagingBuffer(HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *Args);

#endif /* APPLE_AGX_WDDM_H */
