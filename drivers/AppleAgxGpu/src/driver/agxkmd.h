/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXKMD_H
#define AGXKMD_H

/*
 * agxkmd.sys -- shared driver-wide types. See ../../README.md for the
 * architecture this header implements: a non-WDDM KMDF "render node"
 * device, `\\.\AGXKMD`, dispatching IRP_MJ_DEVICE_CONTROL to one handler
 * per kmd-uapi-core ioctl id.
 *
 * REQUIRES THE WDK. Not compiled on this host -- see ../../README.md
 * "Build reality". Every WDK type used below (NTSTATUS, WDFDEVICE,
 * WDFQUEUE, WDFREQUEST, WDFSPINLOCK, PWDFDEVICE_INIT, DEVICE_OBJECT, IRP,
 * GUID/DEFINE_GUID, DbgPrintEx, ...) comes from <ntddk.h>/<wdf.h>, which
 * this project does not vendor (see NEEDS-HARDWARE.md "Build reality" note
 * and the roadmap's signing section for why: this is a lab-only,
 * test-signed, demand-start driver. build-macos.sh cross-compiles it against
 * the staged WDK/SDK and verifies the resulting ARM64 KMDF image).
 */

#include <ntifs.h>
#include <wdf.h>

/* The seams this driver is a thin shell around. Paths are relative to
 * drivers/AppleAgxGpu/src/driver/ (this repo's layout: the seams live in
 * ../../cores/<seam>/. ASC/RTKit is intentionally the shared driver-level
 * implementation in drivers/AppleRtkit, composed through an AGX-specific
 * UAT transport instead of a private codec copy. */
#include "../../cores/agx-cmdstream-core/agx_cmdstream.h"
#include "../../cores/agx-cmdstream-core/agx_channel_publish.h"
#include "../../cores/agx-cmdstream-core/agx_publication_coordinator.h"
#include "../../cores/agx-cmdstream-core/agx_completion_fifo.h"
#include "../../cores/agx-cmdstream-core/agx_buffer_backing.h"
#include "../../cores/agx-cmdstream-core/agx_buffer_growth.h"
#include "../../cores/agx-cmdstream-core/agx_buffer_slot.h"
#include "../../cores/agx-cmdstream-core/agx_event_backing.h"
#include "../../cores/agx-cmdstream-core/agx_event_drain.h"
#include "../../cores/agx-cmdstream-core/agx_event_completion.h"
#include "../../cores/agx-cmdstream-core/agx_queue.h"
#include "../../cores/agx-cmdstream-core/agx_queue_backing.h"
#include "../../cores/agx-cmdstream-core/agx_notifier_threshold.h"
#include "../../cores/agx-cmdstream-core/agx_queue_memory.h"
#include "../../cores/agx-cmdstream-core/agx_queue_tpc.h"
#include "../../cores/agx-cmdstream-core/agx_submit_plan.h"
#include "../../cores/agx-cmdstream-core/agx_compute_work.h"
#include "../../cores/agx-cmdstream-core/agx_render_work.h"
#include "../../cores/agx-cmdstream-core/agx_heap.h"
#include "../../cores/agx-cmdstream-core/agx_heap_set.h"
#include "../../cores/agx-cmdstream-core/agx_submission_memory.h"
#include "../../cores/agx-cmdstream-core/agx_submission_bindings.h"
#include "../../cores/agx-cmdstream-core/agx_submission_materialize.h"
#include "../../cores/agx-cmdstream-core/agx_submission_ring.h"
#include "../../cores/agx-cmdstream-core/agx_submission_ring_publish.h"
#include "../../cores/agx-cmdstream-core/agx_submission_retirement.h"
#include "../../cores/agx-cmdstream-core/agx_submission_arm.h"
#include "../../cores/agx-cmdstream-core/agx_submission_owner.h"
#include "../../cores/kmd-uapi-core/kmd_diag.h"
#include "../../cores/agx-sync-wait-core/agx_sync_wait.h"
#include "../../cores/agx-cmdstream-core/agx_vm_heap.h"
#include "../../cores/agx-dsd-core/agx_dsd.h"
#include "../../cores/agx-time-core/agx_time.h"
#include "../../cores/agx-timestamp-object-core/agx_timestamp_object.h"
#include "../../cores/agx-timestamp-object-core/agx_timestamp_platform.h"
#include "../../cores/agx-resource-core/agx_resource.h"
#include "../../cores/agx-carveout-core/agx_carveout.h"
#include "../../cores/agx-recovery-core/agx_recovery.h"
#include "../../cores/agx-initdata-core/agx_initdata.h"
#include "../../cores/agx-hwdata-iomap-core/agx_hwdata_iomap.h"
#include "../../cores/agx-rtkit-transport-core/agx_rtkit_transport.h"
#include "../../cores/agx-uat-core/agx_uat.h"
#include "../../cores/apple-pmgr-core/apple_pmgr.h"
#include "../../cores/agx-start-guard-core/agx_start_guard.h"
#include "../../../AppleRtkit/AppleAscCore.h"
#include "../../../AppleRtkit/AppleRtkitCore.h"
#include "../../../AppleRtkit/AppleRtkitRuntimeCore.h"
#include "../../cores/kmd-syncobj-core/kmd_syncobj.h"
#include "../../cores/kmd-uapi-core/kmd_uapi.h"
#include "../../cores/agx-async-sync-core/agx_async_sync.h"

/* The host-compilable portable slice (../portable/) -- ioctl argument
 * validation, object-table bookkeeping, and ctl-code dispatch decode. The
 * driver-side code below is a WDF-synchronized wrapper around exactly
 * these functions; see ../../README.md "Build reality". */
#include "../portable/agxkmd_dispatch.h"

/* The fixed-width REG_BINARY start record this driver publishes under its
 * own PLUGPLAY_REGKEY_DRIVER software key. Every start failure is otherwise
 * invisible from the desktop: KMDF replaces this driver's real NTSTATUS with
 * the constant STATUS_DEVICE_POWER_FAILURE. */
#include "AppleAgxGpuTelemetry.h"
#include "../portable/agxkmd_objtable.h"
#include "../portable/agxkmd_validate.h"
#include "../portable/agxkmd_t6020_params.h"
#include "../portable/agxkmd_async_submit.h"

#include "agxkmd_todo.h"

/* Bound the journal allocated by one transactional page-table mutation.
 * VM_BIND and close-time teardown both honor this limit. */
#define AGXKMD_UAT_MAX_BATCH_PAGES 262144ull /* 4 GiB at 16 KiB/page */
#define AGXKMD_MAX_KERNEL_MAPPINGS 768u

/* The one chip this driver is pinned to. The same value is measured into
 * GET_PARAMS by agxkmd_t6020_params.c:15 and is the HwDataB anchor the
 * io_mappings precheck requires at +0x968 before writing anything. */
#define AGXKMD_CHIP_ID_T6020 0x6020u

/* One DIRQL ISR pass drains at most this many I2A messages.  A circular ring
 * sacrifices one slot to distinguish full from empty, so capacity must be
 * strictly greater than the number of messages it promises to retain.  Keep
 * several complete ISR bursts as headroom while the PASSIVE consumer applies
 * an Event transaction; .74's capacity==limit off-by-one poisoned after the
 * 1024th message even when no protocol message was actually excessive. */
#define AGXKMD_MAILBOX_SERVICE_LIMIT 1024u
#define AGXKMD_MAILBOX_RING_BURSTS 8u
#define AGXKMD_MAILBOX_RING_CAPACITY \
    (AGXKMD_MAILBOX_SERVICE_LIMIT * AGXKMD_MAILBOX_RING_BURSTS + 1u)

/* Exact current-Linux-Asahi context-0 protection classes. Keep this typed:
 * accepting a caller-supplied raw PTE would let a firmware allocation escape
 * the visibility/cacheability contract pinned in pgtable.rs. */
typedef enum _AGXKMD_UAT_KERNEL_PROTECTION {
    AgxkmdUatKernelFwPrivateRw = 0,
    AgxkmdUatKernelGpuRoFwPrivateRw,
    AgxkmdUatKernelFwSharedRw,
    AgxkmdUatKernelFwSharedRo,
    AgxkmdUatKernelGpuSharedRw,
    /* Firmware AND GPU shared RW, uncached: AP_FW_GPU (0) with both RW bits.
     * Asahi's kernel `gpu` allocator (IOVA_KERN_GPU_RANGE 0xffffffac...)
     * maps with PROT_GPU_FW_SHARED_RW = from_bits(AP_FW_GPU, 1, 1) --
     * pgtable.rs:107,157. This is the class the G14X Scene control word
     * needs: the GPU writes it from user contexts AND the firmware accesses
     * it. AP_GPU (2) instead makes the page invisible to the firmware. */
    AgxkmdUatKernelGpuFwSharedRw,
    /* HwDataB.io_mappings register apertures: Device memattr (attridx 1),
     * firmware-only, VA inside IOVA_KERN_MMIO_RANGE. pgtable.rs
     * PROT_FW_MMIO_RW / PROT_FW_MMIO_RO. */
    AgxkmdUatKernelFwMmioRw,
    AgxkmdUatKernelFwMmioRo,
    /* SGX SRAM: firmware-shared UNCACHED bits (same PTE as FwSharedRw) but
     * the VA lives in IOVA_KERN_MMIO_RANGE, because Asahi allocates
     * sgx_sram_ptr's VA from the MMIO allocator while mapping it
     * PROT_FW_SHARED_RW (gpu.rs:584-603). A separate class so the range
     * validator can keep FwSharedRw out of the MMIO window. */
    AgxkmdUatKernelFwSharedRwMmioVa,
    AgxkmdUatKernelProtectionCount
} AGXKMD_UAT_KERNEL_PROTECTION;

typedef struct _AGXKMD_KERNEL_MAPPING {
    BOOLEAN InUse;
    uint64_t DeviceAddress;
    SIZE_T PageCount;
    AGXKMD_UAT_KERNEL_PROTECTION Protection;
} AGXKMD_KERNEL_MAPPING, *PAGXKMD_KERNEL_MAPPING;

/* One io_mappings entry's (or the SGX SRAM's) live UAT alias, retained so
 * teardown can unmap exactly what was mapped. */
typedef struct _AGXKMD_MMIO_MAPPING {
    BOOLEAN InUse;
    uint64_t Dva;
    SIZE_T PageCount;
} AGXKMD_MMIO_MAPPING, *PAGXKMD_MMIO_MAPPING;

/* Cached or noncached host backing grouped into physically
 * contiguous/aligned 16-KiB UAT pages. The owner must unmap every UAT alias
 * before releasing this record. */
typedef struct _AGXKMD_KERNEL_ALLOCATION {
    PMDL Mdl;
    PVOID CpuAddress;
    uint64_t *PhysicalPages;
    SIZE_T PageCount;
    SIZE_T Size;
    MEMORY_CACHING_TYPE CacheType;
} AGXKMD_KERNEL_ALLOCATION, *PAGXKMD_KERNEL_ALLOCATION;

typedef struct _AGXKMD_HEAP_RUNTIME AGXKMD_HEAP_RUNTIME,
    *PAGXKMD_HEAP_RUNTIME;
typedef struct _AGXKMD_VM_HEAP_RUNTIME AGXKMD_VM_HEAP_RUNTIME,
    *PAGXKMD_VM_HEAP_RUNTIME;
typedef struct _AGXKMD_QUEUE_MEMORY_RUNTIME AGXKMD_QUEUE_MEMORY_RUNTIME,
    *PAGXKMD_QUEUE_MEMORY_RUNTIME;
typedef struct _AGXKMD_SUBMISSION_MEMORY_RUNTIME
    AGXKMD_SUBMISSION_MEMORY_RUNTIME, *PAGXKMD_SUBMISSION_MEMORY_RUNTIME;
typedef struct _AGXKMD_SUBMISSION_COMPLETION_RUNTIME
    AGXKMD_SUBMISSION_COMPLETION_RUNTIME,
    *PAGXKMD_SUBMISSION_COMPLETION_RUNTIME;
typedef struct _AGXKMD_SUBMISSION_PUBLICATION_RUNTIME
    AGXKMD_SUBMISSION_PUBLICATION_RUNTIME,
    *PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME;
typedef struct _AGXKMD_EVENT_MEMORY_RUNTIME AGXKMD_EVENT_MEMORY_RUNTIME,
    *PAGXKMD_EVENT_MEMORY_RUNTIME;
typedef struct _AGXKMD_ASYNC_SUBMISSION_CONTEXT
    AGXKMD_ASYNC_SUBMISSION_CONTEXT, *PAGXKMD_ASYNC_SUBMISSION_CONTEXT;

#define AGXKMD_SUBMIT_POOL_TAG 'SKGA'
#define AGXKMD_SUBMIT_PLAN_POOL_TAG 'PKGA'
#define AGXKMD_ASYNC_CONTEXT_POOL_TAG 'AKGA'
#define AGXKMD_CARVEOUT_POOL_TAG 'CKGA'
#define AGXKMD_MMIO_PAGES_POOL_TAG 'MKGA'
#define AGXKMD_ASYNC_MAX_TIMESTAMP_REFS \
    (NTASI_AGX_SUBMIT_MAX_HW_COMMANDS * 4u)
#define AGXKMD_ASYNC_CANCEL_UNMARKED 0L
#define AGXKMD_ASYNC_CANCEL_MARKED 1L
#define AGXKMD_ASYNC_CANCEL_OWNED 2L
#define AGXKMD_ASYNC_CANCEL_CALLBACK 3L
#define AGXKMD_REQUEST_KIND_NONE 0L
#define AGXKMD_REQUEST_KIND_SYNC_WAIT 2L

typedef struct _AGXKMD_HEAP_ALLOCATION_SPEC {
    enum ntasi_agx_heap_class HeapClass;
    uint16_t Role;
    uint16_t Reserved;
    uint64_t Size;
    uint64_t Alignment;
} AGXKMD_HEAP_ALLOCATION_SPEC, *PAGXKMD_HEAP_ALLOCATION_SPEC;

/* Pool-allocate this object; it is intentionally much larger than the kernel
 * stack because it retains the complete fixed-capacity cross-heap token set. */
typedef struct _AGXKMD_HEAP_PREPARED_TRANSACTION {
    struct ntasi_agx_heap_transaction Transaction;
    PVOID CpuAddress[NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS];
    BOOLEAN Valid;
} AGXKMD_HEAP_PREPARED_TRANSACTION,
    *PAGXKMD_HEAP_PREPARED_TRANSACTION;

/* Pool-allocated, ordered subset of one submission plan. PlanIndex maps each
 * transaction allocation/CPU address back to the original plan->vm slot. */
typedef struct _AGXKMD_VM_HEAP_PREPARED_TRANSACTION {
    struct ntasi_agx_vm_heap_transaction Transaction;
    PVOID CpuAddress[NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS];
    uint16_t PlanIndex[NTASI_AGX_VM_HEAP_MAX_ALLOCATIONS];
    uint32_t VmId;
    uint8_t Lifetime;
    BOOLEAN Valid;
} AGXKMD_VM_HEAP_PREPARED_TRANSACTION,
    *PAGXKMD_VM_HEAP_PREPARED_TRANSACTION;

/*
 * ::Lifetime shares one uint8_t between two numbering domains: the CORE enum
 * ntasi_agx_submission_memory_lifetime (SUBMISSION=0, QUEUE_BUFFER=1), written
 * by the plan-driven AgxkmdVmHeapTransactionPrepare, and this driver-only
 * value used by the queue-level heap paths that bypass the plan. Keep the
 * ranges disjoint, and always compare against the domain the transaction was
 * actually prepared in -- comparing a plan-prepared transaction against this
 * constant is what made the render TPC detach permanently unreachable.
 */
#define AGXKMD_VM_HEAP_LIFETIME_QUEUE_PERSISTENT 2u

/*
 * TEMPORARY A/B SWITCH -- not a shipping knob.
 *
 * With the reservation and TPC-detach defects fixed, the render is published
 * correctly and the firmware CONSUMES it (ring rptr advances on both pipes)
 * but never completes it: no stamp, no event, no fault, no timeout, while a
 * pure compute submitted moments earlier finishes in 12 ms. The InitBuffer is
 * the one command in that ring the firmware had never executed before, so
 * suppressing it separates "stalled on InitBuffer" from "stalled in the vertex
 * work itself". Set to 1 to suppress; both the reservation sizing and the
 * prepare's mask must agree or the submission is refused, so the switch is
 * read in both places.
 */
#define AGXKMD_DEBUG_SUPPRESS_INIT_BUFFER 0
/* Flip the firmware's ktrace_enable (first u32 of RegionC/globals) to
 * 0xffffffff so the KTRACE/FWLog channels carry the firmware's own account of
 * the TA stall. Diagnostic only; revert to 0 once the stall is understood. */
#define AGXKMD_DEBUG_KTRACE_ENABLE 0
/* Rewrite globals fault_control (RegionC+0x15820) to 0 = hard faults, so the
 * silently-wedging TA produces a named fault instead. Diagnostic. */
#define AGXKMD_DEBUG_HARD_FAULTS 0
/* Null-VDM A/B: overwrite the first word of the render's VDM control stream
 * with STREAM_TERMINATE (0xc0000000) at submit, so the TA sees an empty
 * stream. Vertex stamp firing => the stall lives in Mesa's stream content;
 * still hanging => the stall lives in the driver structures/hardware state. */
#define AGXKMD_DEBUG_NULL_VDM 0
/* Treat firmware TIMEOUT events as non-terminal (no poison, no recovery).
 * Diagnostic for the present-copy timeout; see completion.c. */
#define AGXKMD_DEBUG_IGNORE_TIMEOUT 0
/* Gate the post-fault LIVE UAT/BO sampling in the diag query. It follows VM
 * mappings and may attach to a process that is exiting; keep it OFF for
 * routine queries (the sticky term_* records already name faults safely) and
 * flip to 1 only for an intentional mid-stall capture on a live workload. */
#define AGXKMD_QUERY_LIVE_SAMPLING 0
/*
 * Master gate for every diag-query read that touches memory the DRIVER does
 * not exclusively own: firmware channel-shared mappings, physical-page dumps
 * of user command streams, and UAT page-table walks.
 *
 * These are the ONLY thing that has ever bugchecked this guest. Mechanism
 * (pinned on hardware, `abg hv state` + llvm-symbolizer): after a firmware
 * fault/recovery those mappings are gone, the dump memcpy takes a kernel-mode
 * access violation (measured FAR 0xfffff7e980005000), and it surfaces as
 * SYSTEM_SERVICE_EXCEPTION 0x3B because it happened inside the ioctl syscall.
 * SEH does NOT help -- on ARM64 the unwind re-faults on the same dead mapping
 * and recurses __C_specific_handler/RtlUnwindEx until the kernel stack
 * overflows (KiKernelStackException), which is strictly worse.
 *
 * Everything still reported with this at 0 comes from driver-owned context
 * fields (the sticky term, counter and stamp records) and cannot fault. Turn it on
 * only for a deliberate capture on a HEALTHY device, never after a fault.
 */
#define AGXKMD_QUERY_MEMORY_DUMPS 0
/*
 * Release-safe subset of the live initdata query.  The twelve pipe-channel
 * state words live in the driver's own nonpaged CHANNEL_SHARED allocation;
 * unlike the dumps above, sampling them neither maps physical memory nor
 * follows a BO/user VA.  uat.c additionally holds MailboxWorkLock across the
 * bounded reads, excluding the interrupt/recovery owner and D0Exit's firmware
 * shutdown/initdata release.  Keep this gate independent: setting it must
 * never enable Stats/FWLog copies, UAT walks, MMIO, or BO dumps.
 */
#define AGXKMD_QUERY_PIPE_CHANNELS 1
/*
 * Release-safe live sample of the last render queue's persistent BufferManager
 * allocations.  QueueMemory is KMD-created nonpaged backing retained while
 * Published; QueueLock excludes queue disposal while the bounded sample runs.
 * This gate must never enable UAT walks or copies through a BO/user VA.
 */
#define AGXKMD_QUERY_QUEUE_MEMORY 1
/*
 * Intentional live-process-only diagnostic.  The UAT walk itself is
 * driver-owned, but the subsequent stream copy attaches to the BO owner's
 * userspace mapping.  That VA dies with the process even when deferred KMD
 * cleanup still retains the BO/process identity.  A routine post-run query
 * therefore must never enter this path: the ARM64 memcpy abort is not safely
 * recoverable with SEH and surfaces as SYSTEM_SERVICE_EXCEPTION (0x3B).
 * Enable only for a bounded `--linger-ms N` capture while the producer is
 * demonstrably alive; production/repeated-process builds keep it off.
 */
#define AGXKMD_QUERY_BO_DUMPS 0

typedef struct _AGXKMD_INITDATA_ALLOCATION {
    AGXKMD_KERNEL_ALLOCATION Backing;
    uint64_t PrimaryDva;
    uint64_t SecondaryDva;
    BOOLEAN PrimaryMapped;
    BOOLEAN SecondaryMapped;
} AGXKMD_INITDATA_ALLOCATION, *PAGXKMD_INITDATA_ALLOCATION;

/*
 * Device interface GUID for `\\.\AGXKMD` (drivers/AppleAgxGpu/README.md
 * SS4/SS5.4 calls this `GUID_DEVINTERFACE_NTAGX`, "name illustrative" -- this
 * skeleton commits to the task's concrete AGXKMD naming). PLACEHOLDER VALUE:
 * regenerate with `uuidgen` (or `New-Guid` on a real Windows box) before
 * this driver is ever installed anywhere two copies of this GUID could
 * collide; a placeholder is fine for a skeleton nobody links yet.
 */
DEFINE_GUID(GUID_DEVINTERFACE_AGXKMD,
    0x5c1b1e9e, 0x6b0b, 0x4b7d, 0x9c, 0x6a, 0x9c, 0x1e, 0x5f, 0x0b, 0x7a, 0x31);

/* Symbolic link name so a UMD can `CreateFile(L"\\\\.\\AGXKMD", ...)`
 * directly instead of walking SetupAPI/CM_Get_Device_Interface_List on the
 * GUID above -- both paths are wired up in device.c; see README.md SS2. */
#define AGXKMD_SYMBOLIC_LINK_NAME L"\\DosDevices\\AGXKMD"
#define AGXKMD_NT_DEVICE_NAME     L"\\Device\\AGXKMD"

typedef struct _AGXKMD_BO_BACKING {
    BOOLEAN InUse;
    BOOLEAN DeferredClose;
    PMDL Mdl;
    SIZE_T Size;
    MEMORY_CACHING_TYPE CacheType;
    PVOID UserVa;
    PEPROCESS OwnerProcess;
    /* Owner PID: the ONLY safe way to reach the owning process from a
     * diagnostic. A user test exits while its BO handle is still open, so
     * OwnerProcess becomes a dangling PEPROCESS -- KeStackAttachProcess on it
     * corrupts and bugchecks 0x3B (measured via `abg hv state`: recursive
     * RtlDispatchException unwind). PsLookupProcessByProcessId(pid) returns a
     * REFERENCED live process or fails cleanly if it exited. */
    HANDLE OwnerProcessId;
    uint32_t UatPageCount;
    uint64_t *UatPagePas; /* one verified 16 KiB-aligned physical base/page */
} AGXKMD_BO_BACKING, *PAGXKMD_BO_BACKING;

typedef struct _AGXKMD_UAT_TABLE {
    LIST_ENTRY Link;
    PVOID Va;
    uint64_t Pa;
    uint32_t Level;
    uint32_t UsedEntries;
    BOOLEAN OwnsMemory;
    BOOLEAN TransactionExisting;
    BOOLEAN TransactionDeferredFree;
} AGXKMD_UAT_TABLE, *PAGXKMD_UAT_TABLE;

typedef struct _AGXKMD_UAT_CONTEXT {
    BOOLEAN InUse;
    BOOLEAN Published;
    uint16_t Reserved;
    uint32_t VmId;
    uint64_t KernelStart;
    uint64_t KernelEnd;
    uint64_t KernelGpuStart;
    uint64_t KernelGpuEnd;
    uint64_t KernelGpuFwEnd;
    PAGXKMD_UAT_TABLE Root[2];
    LIST_ENTRY Tables;
    BOOLEAN TransactionActive;
    PAGXKMD_VM_HEAP_RUNTIME VmHeapRuntime;
} AGXKMD_UAT_CONTEXT, *PAGXKMD_UAT_CONTEXT;

/*
 * Per-adapter device context (one instance; this is a render-node device,
 * not a WDDM adapter, so "the device" and "the one GPU" coincide -- README.md
 * SS1). WDF_DECLARE_CONTEXT_TYPE_WITH_NAME generates
 * AgxkmdGetDeviceContext(WDFDEVICE) below.
 */
typedef struct _AGXKMD_DEVICE_CONTEXT {
    WDFDEVICE WdfDevice;

    /* Opt-in diagnostic stage gates. Both are loaded at the top of
     * EvtDevicePrepareHardware before mapping, PMGR, or interrupt setup. */
    struct ntasi_agx_start_stage_gate StageGate;
    /*
     * The same gate primitive applied to enum apple_agx_gpu_firmware_step
     * instead of enum apple_agx_gpu_stage, so AgxkmdFirmwareBoot()'s interior
     * -- everything inside stage 12 -- can be bisected without a boot. Read
     * from AgxMaxFirmwareStep; absent means "no cap".
     */
    struct ntasi_agx_start_stage_gate FirmwareStepGate;
    /* Set only after KMDF has connected every interrupt and invoked
     * EvtDeviceD0EntryPostInterruptsEnabled. Also exported by diagnostics as
     * positive proof that interrupt connection completed. */
    BOOLEAN StartReachedPostInterrupts;
    /* Non-periodic telemetry timer; it never controls a later start. */
    WDFTIMER StartSettleTimer;

    /* Device -> VM -> BO -> queue object tables (README.md SS5), guarded by
     * this spinlock. The tables themselves are the portable
     * struct agxkmd_objtable (../portable/agxkmd_objtable.h); this context
     * owns the only live instance. */
    WDFSPINLOCK ObjTableLock;
    struct agxkmd_objtable ObjTable;

    /* Syncobj store (kmd-syncobj-core), guarded separately from ObjTableLock
     * so a completion DPC signaling fences (completion.c) never has to take
     * the (potentially longer-held) object-table lock. */
    WDFSPINLOCK SyncLock;
    struct ntasi_kmd_syncobj_store SyncStore;
    struct ntasi_agx_sync_wait_registry SyncWaits;
    WDFTIMER SyncWaitTimer;
    BOOLEAN SyncWaitTimerScheduled;
    /* Handles whose owning file closed while submission_refs was nonzero.
     * Completion clears/destroys them after the final terminal outcome. */
    uint64_t DeferredSyncDestroyMask;

    /* Async SUBMIT acceptance and PASSIVE execution. AsyncLock protects the
     * portable token/FIFO stores, UAPI identity bridge, context registry,
     * queue generations, and work-item coalescing flag. It is never held
     * while QueueLock or a timestamp/UAT wait lock is acquired. */
    WDFSPINLOCK AsyncLock;
    /* Serializes the PASSIVE worker with EvtRequestCancel. */
    WDFWAITLOCK AsyncWorkerLock;
    struct ntasi_agx_async_fence_store AsyncFences;
    struct ntasi_agx_async_scheduler AsyncScheduler;
    struct agxkmd_async_bridge AsyncBridge;
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT
        AsyncContexts[NTASI_AGX_ASYNC_MAX_SUBMISSIONS];
    uint32_t AsyncQueueGeneration[AGXKMD_MAX_QUEUES];
    BOOLEAN SubmissionWorkScheduled;
    BOOLEAN SubmissionWorkReschedule;
    WDFWORKITEM SubmissionWorkItem;

    /* File objects may disappear while their already-accepted async work is
     * still WAITING, READY, or hardware-owned.  The WDF file context cannot
     * own that deferred lifetime.  EvtFileClose copies its bounded ownership
     * vectors into a nonpaged, device-owned record on this list.  The passive
     * worker first retires every queue and only then unmaps bindings/releases
     * BOs and VMs.  This spin lock protects only list/scheduling scalars and is
     * never held while QueueLock, BindLock, BoLock, or UAT locks are taken. */
    WDFSPINLOCK DeferredFileCleanupLock;
    LIST_ENTRY DeferredFileCleanupList;
    uint32_t DeferredFileCleanupCount;
    BOOLEAN DeferredFileCleanupWorkScheduled;
    BOOLEAN DeferredFileCleanupWorkReschedule;
    WDFWORKITEM DeferredFileCleanupWorkItem;

    /* Submission transaction/event-slot/completion ledger.  The lock spans
     * prepare -> sync materialization -> publish so a completion DPC cannot
     * observe a doorbelled command without its exact output-fence record. */
    WDFSPINLOCK SubmissionLock;
    struct ntasi_agx_queue_store SubmissionStore;
    struct ntasi_agx_submission_owner_store SubmissionOwners;
    /* Same slot index as SubmissionOwners. Pointers are installed before
     * arm and only detached after a terminal outcome signals its outputs. */
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME
        SubmissionOwnerPointers[NTASI_AGX_SUBMISSION_OWNER_MAX];
    /* DPC -> PASSIVE_LEVEL retirement ring, also under SubmissionLock. */
    struct ntasi_agx_completion_fifo CompletionRetirements;
    BOOLEAN CompletionWorkScheduled;
    WDFWORKITEM CompletionWorkItem;
    /*
     * J414s publishes exactly the ASC-v4 I2A recv-not-empty line: a
     * level-triggered, exclusive, LINE-BASED (non-message) AIC interrupt
     * aliased to GSIV 46 through the CSRT ALI2 table.
     *
     * It is handled at DIRQL, not passively. A KMDF passive-level interrupt
     * is connected with CONNECT_FULLY_SPECIFIED and
     * Irql = SynchronizeIrql = PASSIVE_LEVEL (see
     * FxInterrupt::AssignResources, which OVERWRITES the translated
     * descriptor's Level with PASSIVE_LEVEL when PassiveHandling is set, and
     * FxInterrupt::ConnectInternal, which then passes that Irql straight to
     * IoConnectInterruptEx). wdm.h requires SynchronizeIrql to be greater
     * than or equal to the interrupt's own IRQL, and the documented
     * passive-level rule is that the ISR runs at PASSIVE_LEVEL only "if
     * SynchronizeIrql = PASSIVE_LEVEL, and the maximum IRQL of this set of
     * interrupts is PASSIVE_LEVEL". That is true only for SECONDARY
     * (GPIO-backed) interrupts, whose translated Level really is
     * PASSIVE_LEVEL -- which is why drivers/AppleSpi3Diag can passive-handle
     * its nub GPIO 6 line and this driver cannot passive-handle a primary
     * AIC line.
     *
     * The RTKit drain still needs PASSIVE_LEVEL (it allocates pool and maps
     * UAT pages), so the split is Linux apple-mailbox's: the DIRQL ISR does
     * the MMIO-only I2A FIFO drain -- the only thing that deasserts this
     * level line -- into MailboxRing, then queues MailboxInterrupt's
     * EvtInterruptWorkItem, which replays the ring at PASSIVE_LEVEL.
     */
    WDFINTERRUPT MailboxInterrupt;
    /* KMDF interrupt work-item callbacks are not automatically serialized when
     * AutomaticSerialization is false. Hold this PASSIVE lock across the whole
     * Event drain/prepare/apply/rptr-advance transaction so two callbacks can
     * never consume the same firmware rptr snapshot. */
    WDFWAITLOCK MailboxWorkLock;
    /* A reused interrupt work-item callback never waits behind the active
     * consumer.  It sets Pending and returns.  The owner drains to a stable
     * empty ring, then releases ownership with a handoff check so an ISR edge
     * racing the callback return can neither be lost nor create a second
     * Event consumer. */
    volatile LONG MailboxWorkOwner;
    volatile LONG MailboxWorkPending;
    volatile LONG CompletionPathPoisoned;
    /*
     * Raw I2A messages captured by the DIRQL ISR for passive replay.
     *
     * Producer: AgxkmdEvtInterruptIsr at DIRQL, under the interrupt's own
     * spin lock, which is the only writer of Tail.
     * Consumer: the callback that owns MailboxWorkOwner at PASSIVE_LEVEL, the
     * only writer of Head. AutomaticSerialization is false, so reused
     * callbacks may overlap; non-owners set MailboxWorkPending and return,
     * while MailboxWorkLock fences the owner against D0Exit.
     */
    struct ntasi_asc_message MailboxRing[AGXKMD_MAILBOX_RING_CAPACITY];
    volatile LONG MailboxRingHead;
    volatile LONG MailboxRingTail;
    /* A drained message could not be retained because the software ring was
     * actually full.  Budget exhaustion alone is normal level-IRQ
     * backpressure and must never set this flag. Poisons the completion path. */
    volatile LONG MailboxRingOverflow;
    /*
     * One-message replay window. While Active is set the ASC mailbox read
     * accessors in rtkit.c answer I2A_CONTROL/I2A_RECV0/I2A_RECV1 from
     * ReplayMessage instead of MMIO, so the unmodified RTKit runtime service
     * loop consumes the message the ISR already took off the hardware FIFO.
     * A2I (send) accessors are never redirected.
     */
    struct ntasi_asc_message MailboxReplayMessage;
    BOOLEAN MailboxReplayActive;
    BOOLEAN MailboxReplayConsumed;
    /*
     * Fault/Timeout recovery accounting, owned by the passive work item.
     *
     * Recovery is bounded per D0 cycle: a firmware that faults repeatedly must
     * eventually be left alone rather than resumed forever, otherwise a fault
     * storm becomes an unbounded ISR loop. Once the budget is spent the adapter
     * reverts to the original fail-closed quiesce.
     */
    uint32_t RecoveryAttempts;
    uint32_t RecoverySuccesses;
    uint32_t ChannelRecoveryAttempts;
    uint32_t ChannelRecoverySuccesses;
    /* Passive queue create/destroy and persistent backing ownership. */
    WDFWAITLOCK QueueLock;
    /*
     * Retained Asahi allocator-pressure cache-flush command. QueueLock is the
     * single-producer lock for this transaction and every other DeviceControl
     * message.  The garbage snapshot is kept across a timeout; only the exact
     * acknowledged command may license collection of that FIFO prefix.
     */
    struct ntasi_agx_devctrl_destroy_transaction HeapFlushTransaction;
    struct ntasi_agx_heap_garbage_snapshot HeapFlushGarbage;
    BOOLEAN HeapFlushGarbageSnapshotted;
    PAGXKMD_QUEUE_MEMORY_RUNTIME QueueMemory[AGXKMD_MAX_QUEUES];
    /* Stable firmware QueueInfo pointers, captured when persistent queue
     * backing is published.  ChannelError recovery must name the exact
     * event-slot owner's QueueInfo, even after that queue's ledger is failed. */
    uint64_t QueueInfoDva[AGXKMD_MAX_QUEUES][NTASI_AGX_QUEUE_PIPE_COUNT];
    uint32_t QueueGeneration[AGXKMD_MAX_QUEUES];
    BOOLEAN QueueMemoryPublished[AGXKMD_MAX_QUEUES];
    BOOLEAN QueueLedgerCreated[AGXKMD_MAX_QUEUES];
    BOOLEAN QueueRetiring[AGXKMD_MAX_QUEUES];
    /* Abortable SUBMIT ownership, protected by QueueLock.  A failed heap or
     * UAT retirement stays reachable here so the next submit/destroy can
     * retry the exact cleanup instead of leaking an anonymous transaction.
     * No entry may survive the future owner-arm/live-publication boundary. */
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME
        PreparedSubmissionMemory[AGXKMD_MAX_QUEUES];
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME
        PreparedSubmissionCompletion[AGXKMD_MAX_QUEUES];
    BOOLEAN PreparedSubmissionCompletionRetired[AGXKMD_MAX_QUEUES];
    uint64_t PreparedSubmissionToken[AGXKMD_MAX_QUEUES];
    uint32_t PreparedSubmissionOwnerSlot[AGXKMD_MAX_QUEUES];
    BOOLEAN PreparedSubmissionOwnerRegistered[AGXKMD_MAX_QUEUES];
    BOOLEAN PreparedSubmissionOwnerArmed[AGXKMD_MAX_QUEUES];
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME
        PreparedSubmissionPublication[AGXKMD_MAX_QUEUES];
    PAGXKMD_EVENT_MEMORY_RUNTIME EventMemory;
    BOOLEAN EventMemoryPublished;
    BOOLEAN EventMemoryPoisoned;
    /* Linux BufferManager's global 127-slot LRU/sticky allocator. Scene
     * begin/completion is short, allocation-free, and DPC-safe. */
    WDFSPINLOCK BufferSlotLock;
    struct ntasi_agx_buffer_slot_allocator BufferSlots;

    /* MDL allocation and user-address-space mappings may block and therefore
     * use a passive-level wait lock, separate from the portable object-table
     * spin lock. Index is GEM handle - 1. */
    WDFWAITLOCK BoLock;
    AGXKMD_BO_BACKING BoBackings[AGXKMD_MAX_BOS];
    /* GEM_MMAP_OFFSET is a Linux mmap(2) token in the upstream ABI. Windows
     * uses the explicit GEM_MMAP IOCTL instead, but still returns a fresh,
     * page-aligned token for UMDs that exercise the common ABI sequence. */
    uint64_t NextMmapOffsetToken;

    /* Last materialized submission, for the read-only submit diagnostic
     * (cores/kmd-uapi-core/kmd_diag.h). Written under QueueLock on the submit
     * path and read under it again; a plain snapshot, never consulted by any
     * decision the driver makes. Generation is the freshness witness -- a
     * stale record read as current is exactly the class of mistake this whole
     * diagnostic exists to stop. */
    /* Unconditional path counters, incremented before any validation, so
     * "the work item was never built" and "the reader missed it" are
     * distinguishable facts rather than one silent negative. Submission is
     * ASYNCHRONOUS -- AgxkmdIoctlSubmit completes the request as soon as the
     * work is enqueued to the passive worker, and materialization happens
     * later -- so a reader that queries immediately after the ioctl returns
     * legitimately sees a stale generation. */
    volatile LONG DiagSubmitIoctlEntries;
    volatile LONG DiagMaterializeEntries;
    volatile LONG DiagPrepareEntries;
    volatile LONG DiagPrepareFailures;
    /* Sticky most-recent PREPARE failure.  A later successful command must
     * not overwrite it: Honeykrisp normally follows a render ioctl with a
     * compute copy ioctl, and v7 therefore only retained the copy record. */
    struct {
        uint32_t Stage;
        int32_t Status;
        uint32_t HwCommandCount;
        uint32_t FirstCmdType;
        uint32_t InitialGlobalCount;
        uint32_t InitialVmCount;
        uint32_t FinalGlobalCount;
        uint32_t FinalVmCount;
        uint32_t RequiredTvbBlocks;
        uint32_t TpcCount;
        uint32_t HasRender;
        uint64_t SceneMask;
        uint64_t FinalTpcSize;
    } DiagLastPrepareFailure;
    /* Sticky most-recent VM_BIND failure.  Same contract as
     * DiagLastPrepareFailure: written before the failure completes the
     * request, never reset, never overwritten by a later success.  Compute
     * buffers bind fine; swapchain images do not, and this names the refusing
     * gate.  See cores/kmd-uapi-core/kmd_diag.h AGXKMD_DIAG_VMBIND_*. */
    volatile LONG DiagVmBindFailures;
    struct {
        uint32_t Stage;      /* AGXKMD_DIAG_VMBIND_* */
        int32_t Status;      /* NTSTATUS returned */
        uint32_t OpIndex;    /* AGXKMD_DIAG_VMBIND_OP_INDEX_NONE = header-level */
        uint32_t VmId;
        uint32_t NumBinds;
        uint32_t Flags;      /* failing op flags */
        uint32_t Handle;     /* failing op GEM handle */
        uint64_t Offset;     /* failing op offset */
        uint64_t Range;      /* failing op range */
        uint64_t Addr;       /* failing op GPU VA */
        /* v10: the pre-existing binding the failing op collided with
         * (VALIDATE_BATCH AGXKMD_ERR_CONFLICT). ConflictBoHandle=0 = none. */
        uint32_t ConflictBoHandle;
        uint32_t ConflictFlags;
        uint64_t ConflictOffset;
        uint64_t ConflictRange;
        uint64_t ConflictAddr;
    } DiagLastVmBindFailure;
    /*
     * v11 teardown / resource-leak counters.  Cumulative across file closes,
     * never reset, incremented at the exact retention point in
     * AgxkmdEvtFileClose / AgxkmdReleaseFileBindings.  See kmd_diag.h v11.
     * Volatile LONG so the diag-query path can read them without the lock the
     * writer holds; each is independently incremented, never read-modify-
     * written as a group. */
    volatile LONG DiagCloseVmsDestroyed;
    volatile LONG DiagCloseVmsRetained;
    volatile LONG DiagCloseQueuesDestroyed;
    volatile LONG DiagCloseQueuesRetainedBusy;
    volatile LONG DiagCloseBosReleased;
    volatile LONG DiagCloseBosSkippedBindings;
    volatile LONG DiagCloseBosSkippedTimestamp;
    volatile LONG DiagCloseBindingsReleaseOk;
    volatile LONG DiagCloseBindingsReleaseFail;
    /* A failed nonpaged ownership snapshot is a deliberate safe leak: no
     * queue/mapping/backing teardown runs without durable retry identity. */
    volatile LONG DiagDeferredFileCleanupCaptureFailures;
    /*
     * v12 release-bindings failure recorder.  The v11 close_* counters proved
     * AgxkmdReleaseFileBindings fails (close_bindings_release_fail > 0) but the
     * release path calls AgxkmdUatBindBatch / AgxkmdObjBindingValidateBatch
     * directly, NOT through ioctl_vm.c, so the existing DiagLastVmBindFailure
     * recorder never sees it.  These sticky fields capture the LAST failing
     * step inside AgxkmdReleaseFileBindings: step (1=snapshot1, 2=alloc,
     * 3=snapshot2, 4=validate, 5=uat_bind, 6=commit), the NTSTATUS, the vm_id,
     * and the op_index/addr/range/flags of the op that was being processed.
     * Written with InterlockedExchange so the lockless diag query reads a
     * torn-free 32-bit value; the 64-bit op fields use InterlockedExchange64. */
    volatile LONG DiagRelBindFailStep;
    volatile LONG DiagRelBindFailStatus;
    volatile LONG DiagRelBindFailVmId;
    volatile LONG DiagRelBindFailOpIndex;
    volatile LONG64 DiagRelBindFailOpAddr;
    volatile LONG64 DiagRelBindFailOpRange;
    volatile LONG DiagRelBindFailOpFlags;
    /*
     * v12 terminal-event recorder.  The render submit faults the firmware
     * (counter_flags bit5 COMPLETION_POISONED set, bit2 FIRMWARE_BOOTED clear),
     * and the v11 close_* / rel_bind_fail counters proved it but did not name
     * the fault.  These sticky fields capture the LAST terminal event the
     * completion work item drained: kind (1=FAULT,2=TIMEOUT,3=CHANNEL_ERROR),
     * the channel pipe_type/slot/value/observed_stamp, the timeout_slot, the
     * fired_count + first observed stamp, and the recovery attempt's NTSTATUS.
     * Written with InterlockedExchange[64] from the completion work item. */
    volatile LONG DiagTermEventCount;
    volatile LONG DiagTermEventKind;
    volatile LONG DiagTermEventPipeType;
    volatile LONG DiagTermEventSlot;
    volatile LONG DiagTermEventValue;
    volatile LONG DiagTermEventObservedStamp;
    volatile LONG DiagTermEventTimeoutSlot;
    volatile LONG DiagTermEventFiredCount;
    volatile LONG DiagTermEventFiredStamp0;
    volatile LONG DiagTermEventRecoverRc;
    /*
     * v15: the queue's notifier + workqueue-ring state SAMPLED AT FAULT TIME.
     *
     * WHY THIS EXISTS. AgxkmdQueueMemoryDiagSample refuses an unpublished
     * runtime, and the queue is unpublished during teardown -- which happens
     * before any user-mode probe can run, because the driver resolves the
     * submission itself after the terminal event. So every post-mortem read of
     * notifier_threshold / wq_* returned all zeros with notifier_sampled == 0,
     * i.e. NOT MEASURED. Reading those zeros as measurements is exactly the
     * "a telemetry field must be able to say 'not taken'" failure, and it cost
     * a full hardware round to tell the two apart.
     *
     * These are captured inside the completion work item, at the instant the
     * terminal event is recorded, while the queue is still published. Sampled
     * is the licence: 0 means the capture never ran (no fault, or the queue
     * was already gone), and only a non-zero Sampled makes the rest readable.
     * Asahi's threshold is the documented gate on every firmware completion
     * (queue/mod.rs:284-330), so "was the fragment's notification gated?" is
     * answerable only from a value read at this exact point. */
    volatile LONG DiagTermEventQueueSampled;
    volatile LONG DiagTermEventQueueId;
    volatile LONG64 DiagTermEventThreshold;
    volatile LONG DiagTermEventNotifierGeneration;
    volatile LONG DiagTermEventNotifierCurCount;
    volatile LONG DiagTermEventWqSampled;
    volatile LONG DiagTermEventWqGpuDoneptr[NTASI_AGX_G14X_PIPE_COUNT];
    volatile LONG DiagTermEventWqGpuRptr[NTASI_AGX_G14X_PIPE_COUNT];
    volatile LONG DiagTermEventWqCpuWptr[NTASI_AGX_G14X_PIPE_COUNT];
    /*
     * v16: what the driver actually PUBLISHED for the render, recorded in the
     * publication path itself.
     *
     * WHY NOT JUST SAMPLE THE QUEUE. Queue ids are REUSED. Honeykrisp's
     * render queue is destroyed after the render faults and the trailing
     * compute copy's brand-new queue reclaims the same id, so a fault-time
     * sample of "queue 1" reads the copy's fresh rings -- TA/3D wptr 0, CL
     * wptr 1, threshold 1 -- and none of it describes the render. Recording
     * the render's own reservation at publication time is the only reading
     * that cannot be aliased by a later queue with the same id.
     *
     * EndWptr[pipe] is the ring write pointer this submission committed for
     * that pipe, PipeMask says which pipes it armed (a render arms 0 and 1),
     * DoorbellMask is what the transport actually rang, and Threshold is the
     * notifier gate immediately after this render's raise. Sampled is the
     * licence: 0 means no render was ever published. */
    volatile LONG DiagRenderPubSampled;
    volatile LONG DiagRenderPubQueueId;
    volatile LONG DiagRenderPubPipeMask;
    volatile LONG DiagRenderPubEndWptr[NTASI_AGX_G14X_PIPE_COUNT];
    volatile LONG DiagRenderPubDoorbellMask;
    volatile LONG64 DiagRenderPubThreshold;
    /*
     * The render's publication STAGE and the status that stopped it. v16
     * proved the render never reaches the notifier-threshold raise while the
     * trailing compute copy does -- so the render is refused somewhere inside
     * AgxkmdSubmissionPublicationStagePreDoorbellLocked, and every gate in
     * there collapses to the same STATUS_INVALID_DEVICE_STATE. Stage names
     * which gate; Status carries the NTSTATUS it returned. See
     * AGXKMD_DIAG_RPUB_* below. */
    volatile LONG DiagRenderPubStage;
    volatile LONG DiagRenderPubStatus;
    /* The RENDER submit ioctl's own fate, recorded at the single unlock exit
     * in submit.c. DiagLastSubmit is overwritten by the compute copy that
     * follows every render, so Reached/FinalStatus for the render itself are
     * otherwise unreadable -- and v16 showed the render never even reaches
     * publication, which means the stage that refuses it is upstream of
     * anything the publication instrumentation can see. */
    volatile LONG DiagRenderSubmitSampled;
    volatile LONG DiagRenderSubmitReached;
    volatile LONG DiagRenderSubmitStage;
    /* One bit per PublishBacking guard term (source order). Sampled even on
     * success, so mask 0 means "guard passed", not "never evaluated". */
    volatile LONG DiagRenderPublishGuardSampled;
    volatile LONG DiagRenderPublishGuard;
    /* Which call inside PublishBacking was last entered: 1 Vm publish,
     * 2 TpcVm publish, 3 TpcVm detach, 4 Global publish, 5 queue TPC publish,
     * 99 completed. The guard passed (mask 0) yet the function still refused,
     * so the refusal is in the body and every one of these had never run for a
     * render before. */
    volatile LONG DiagRenderPublishStep;
    volatile LONG DiagRenderSubmitStatus;
    volatile LONG DiagRenderSubmitStageStatus;
    volatile LONG DiagRenderSubmitOpAcquireStatus;
    /* The render's own materialize / shadow-ring-compose returns. Both collapse
     * to STATUS_DEVICE_CONFIGURATION_ERROR in the caller, so the NTSTATUS alone
     * cannot say which refused -- and the trailing compute copy overwrites the
     * DiagLastSubmit equivalents. */
    volatile LONG DiagRenderMaterializeSampled;
    volatile LONG DiagRenderMaterializeRc;
    volatile LONG DiagRenderRingComposeRc;
    volatile LONG DiagRenderMaterializeSite;
    volatile LONG DiagRenderMaterializePipe;
    volatile LONG DiagRenderMaterializeExpected;
    volatile LONG DiagRenderMaterializeActual;
    /*
     * Completion-path counters. Same contract as the two above -- incremented
     * at the top of the path they name, before any validation, never reset --
     * and published together with a version word so that "this KMD never
     * wrote the block" is a different reading from "the count is zero". See
     * cores/kmd-uapi-core/kmd_diag.h for what each one decides.
     *
     * These exist because the fence's latency is constant within a process
     * and differs across processes, which is the signature of a fixed-phase
     * mechanism rather than of a GPU doing work -- and nothing else in this
     * driver could tell an ISR that never fires from one that fires and is
     * rejected. Read-only from the diagnostic; nothing here feeds a decision.
     */
    volatile LONG DiagIsrEntries;
    volatile LONG DiagIsrClaims;
    volatile LONG DiagIsrMessages;
    volatile LONG DiagIsrWorkItemQueues;
    volatile LONG DiagInterruptWorkItemEntries;
    volatile LONG DiagEventDrainPolls;
    volatile LONG DiagEventDrainEvents;
    volatile LONG DiagOutcomeDispatchEntries;
    volatile LONG DiagOutcomeSignalsHardware;
    volatile LONG DiagOutcomeSignalsHost;
    volatile LONG DiagSyncWaitPends;
    volatile LONG DiagSyncWaitTimerStarts;
    volatile LONG DiagSyncWaitTimerEntries;
    volatile LONG DiagSyncWaitCompletions;
    volatile LONG DiagSyncWaitCompletionsFromTimer;
    /*
     * Wait forensics. The counters above proved no fence is ever signalled by
     * this driver while the wait still returns success without pending; these
     * say WHY that wait was satisfied, rather than leaving it to be inferred
     * from a set of alternatives that static reading has already exhausted.
     */
    volatile LONG DiagSyncobjWaitIoctlEntries;
    volatile LONG DiagSyncobjTimelineWaitIoctlEntries;
    volatile LONG DiagWaitEvalEntries;
    volatile LONG DiagWaitEvalSatisfied;
    volatile LONG DiagWaitEvalSatisfiedPreSubmit;
    volatile LONG DiagWaitEvalSatisfiedPostSubmit;
    volatile LONG DiagWaitEvalPending;
    volatile LONG DiagWaitEvalEnoent;
    volatile LONG DiagWaitEvalTimeout;
    volatile LONG DiagWaitEvalError;
    volatile LONG DiagSyncobjCreateCalls;
    volatile LONG DiagSyncobjCreateSignaled;
    volatile LONG DiagSyncobjCreateSignaledPreSubmit;
    volatile LONG DiagSyncobjSignalCalls;
    volatile LONG DiagSyncobjResetCalls;
    volatile LONG DiagSyncobjTimelineSignalCalls;
    volatile LONG DiagOutputSignalCalls;
    /* How many out-syncs SUBMIT actually derived from the ioctl, by kind.
     * The async worker's arm is gated on a nonzero count, so zero here means
     * nothing was ever armed and the fence's payload was never touched. */
    volatile LONG DiagOutputArmCalls;
    volatile LONG DiagOutputArmBinary;
    volatile LONG DiagOutputArmTimeline;
    /*
     * One-shot snapshot of the first inline-satisfied wait, taken under
     * SyncLock from the same store the evaluator read, at that instant.
     * DiagInlineClaim is the claim gate: exactly one writer ever fills the
     * record, and DiagInlineWait.Valid is published last so a reader can
     * never see a half-written record as a complete one.
     */
    volatile LONG DiagInlineClaim;
    struct {
        uint32_t Valid;
        uint32_t SubmitEntriesAtCapture;
        uint32_t FromTimelineIoctl;
        uint32_t Handle;
        uint32_t Count;
        uint32_t Flags;
        uint32_t FirstIndex;
        uint32_t ObjInUse;
        uint32_t ObjKind;
        uint32_t BinarySignaled;
        uint32_t SubmissionRefs;
        uint64_t RequestedPoint;
        uint64_t SignaledPoint;
        uint64_t SubmittedPoint;
        int64_t  TimeoutNanoseconds;
    } DiagInlineWait;
    struct {
        uint32_t Generation;
        uint32_t QueueId;
        uint32_t QueueVmId;
        uint32_t VmSlot;
        uint32_t CmdbufSize;
        uint32_t HardwareCommandCount;
        uint32_t CommandCount[3];
        uint32_t EventCount[3];
        BOOLEAN HasCompute;
        uint32_t ComputeFlags;
        uint64_t UscExecBase;
        uint64_t CdmCtrlStreamBase;
        uint64_t CdmCtrlStreamEnd;
        uint64_t SamplerHeap;
        uint64_t HelperData;
        uint32_t HelperBinary;
        uint32_t HelperCfg;
        /* v5: the reservation facts the pipeline probes are read against.
         * EventSlot[pipe] is the GLOBAL event slot (0..127) the armed pipe
         * signals, 0xffffffff for a pipe outside PipeMask;
         * NotificationCount is the value the publication-stage threshold
         * raise adds, so the sampled notifier_threshold can be checked
         * against what was supposed to be added. */
        uint32_t PipeMask;
        uint32_t NotificationCount;
        uint32_t EventSlot[3];
        uint32_t StartStamp[3];
        uint32_t TargetStamp[3];
        /* v6: submit-fate breadcrumb + per-gate NTSTATUS, written as the submit
         * passes each gate and published last (FateFence == Generation) so a
         * reader can tell fate belongs to this submission. See kmd_diag.h. */
        uint32_t FateFence;       /* == Generation when fate block is complete */
        uint32_t Reached;
        int32_t  FinalStatus;
        int32_t  OpAcquireStatus;
        int32_t  StageStatus;
        int32_t  ThresholdStatus;
        uint32_t ThresholdRaiseRc;
        int32_t  TransportStatus;
        uint32_t DoorbellSentMask;
        /* v7: the materialize refusal. Reached == ENTRY says the submit died
         * inside Materialize; MaterializeRc is the core's own return, and the
         * rest are the validate_topology() operands, so the exact gate that
         * refused is read off the query. Written under the same QueueLock as
         * the fate block; MaterializeRcSampled licenses them. */
        uint32_t MaterializeRcSampled;
        int32_t  MaterializeRc;
        uint32_t MaterializeVmSlot;
        uint32_t MaterializeTvbBlockCount;
        uint64_t MaterializeNotifierDva;
        uint64_t MaterializeUscExecBase;
        uint64_t MaterializeCounterBase;
        uint64_t MaterializeQueueInfoDva[3];
        uint64_t MaterializeStatsDva[3];
        uint32_t MaterializePlanPipeMask;
        uint32_t MaterializeResPipeMask;
        uint32_t MaterializePlanCommandCount[3];
        uint32_t MaterializeResCommandCount[3];
        uint32_t MaterializePlanEventCount[3];
        uint32_t MaterializeResEventCount[3];
        uint32_t MaterializeResEventSlot[3];
        uint32_t MaterializeMemoryCommandCount;
        uint32_t MaterializeBindingsCommandCount;
        uint32_t MaterializeHwCommandCount;
    } DiagLastSubmit;

    /* v13 (0.13.0.15): sticky most-recent RENDER submit. DiagLastSubmit is
     * overwritten by every submit, and Honeykrisp follows a render ioctl with
     * a compute-copy ioctl, so the render that faults the firmware is always
     * clobbered by the copy. This record only updates when the materialized
     * submit contains a RENDER command, so the render payload (helper/eot/
     * bg/depth/stencil) and its reservation (event slots/stamps) survive the
     * copy. Generation is published last as a fence. Pair with
     * DiagRenderSubmitCount/DiagComputeSubmitCount to confirm a render ran. */
    volatile LONG DiagRenderSubmitCount;
    volatile LONG DiagComputeSubmitCount;
    struct {
        uint32_t Generation;      /* fence; 0 = no render seen yet */
        uint32_t PipeMask;        /* render == 0x3 (vtx+frag) */
        uint32_t EventSlot[3];    /* global event slots; UINT32_MAX if unarmed */
        uint32_t StartStamp[3];
        uint32_t TargetStamp[3];
        uint64_t VdmCtrlStreamBase;
        uint32_t VertexHelperBinary;
        uint32_t VertexHelperCfg;
        uint64_t VertexHelperData;
        uint32_t FragmentHelperBinary;
        uint32_t FragmentHelperCfg;
        uint64_t FragmentHelperData;
        uint32_t BgUsc;
        uint32_t BgRsrcSpec;
        uint32_t EotUsc;
        uint32_t EotRsrcSpec;
        uint32_t PartialBgUsc;
        uint32_t PartialBgRsrcSpec;
        uint32_t PartialEotUsc;
        uint32_t PartialEotRsrcSpec;
        uint64_t DepthBase;
        uint64_t DepthStride;
        uint64_t StencilBase;
        uint64_t StencilStride;
        uint64_t ZlsCtrl;
        uint32_t IspZlsPixels;
        uint16_t WidthPx;
        uint16_t HeightPx;
        uint16_t Layers;
        uint8_t  Samples;
        uint8_t  SampleSizeB;
        uint64_t UscExecBase;     /* from resources (queue-global) */
        uint32_t TvbBlockCount;   /* from resources (KMD scene alloc) */
        uint32_t QueueId;         /* the RENDER's queue, not the trailing copy's */
        uint32_t Pad;
        /* v25: vertex-only buffer DVAs, by role:
         * 0 scene, 1 tvb_tilemap, 2 tvb_heapmeta, 3 render_preempt,
         * 4 aux_fb, 5 tpc. Translated in the render VM by the diag query. */
        uint64_t TvbDva[8];
        uint32_t Clustering;      /* effective vertex clustering for this render */
        struct ntasi_agx_g14x_render_tile_info TileInfo;
        uint32_t TileInfoValid;
        uint32_t UtileW;
        uint32_t UtileH;
        uint32_t ClusterPad;
    } DiagLastRender;

    /* Context-0 timestamp objects are device-global so retained submission
     * references can finish after the creating file starts close teardown.
     * Every operation holds TimestampLock across the portable transaction
     * and its exact UAT callback. Owner ids are monotonic and never pointer
     * derived, so a later WDF file object cannot inherit stale ownership. */
    WDFWAITLOCK TimestampLock;
    struct ntasi_agx_timestamp_table TimestampObjects;
    uint64_t NextTimestampOwnerId;

    /* UAT page-table allocation/walk mutates pageable bookkeeping and may
     * allocate physically contiguous pages, so it runs at PASSIVE_LEVEL
     * under a wait lock. Context index is vm_id - 1. */
    WDFWAITLOCK UatLock;
    /* Serializes the validate -> hardware transaction -> object-table
     * commit window across VMs. Without this reservation lock, another
     * client's VM_BIND could consume the fixed binding registry capacity
     * after preflight but before commit. */
    WDFWAITLOCK BindLock;
    /* Passive-level owner for heap growth, physical backing, UAT mappings,
     * CPU resolution, and portable heap state transitions. Completion must
     * retire through a passive work item, never directly from the DPC. */
    WDFWAITLOCK HeapLock;
    /* Serializes all per-VM DVA heap/backing lifetimes. Lock order is
     * VmHeapLock -> UatLock; no UAT path acquires VmHeapLock. */
    WDFWAITLOCK VmHeapLock;
    AGXKMD_UAT_CONTEXT UatContexts[AGXKMD_MAX_VMS];
    AGXKMD_UAT_CONTEXT KernelUatContext;
    volatile struct ntasi_agx_uat_handoff *UatHandoff;
    volatile struct ntasi_agx_uat_slot_ttbs *UatTtbat;
    uint64_t KernelTtbr1Pa;
    BOOLEAN MapKernelTtbr1ToUser;
    volatile LONG DiagIgnoredTimeouts;
    /* Sticky: G14X fault registers sampled at the moment a terminal event is
     * recorded, BEFORE recovery resumes the firmware and the state is lost. */
    volatile LONG64 DiagTermFaultInfo;
    volatile LONG64 DiagTermFaultAddr;
    BOOLEAN KernelUatReady;
    AGXKMD_KERNEL_MAPPING KernelMappings[AGXKMD_MAX_KERNEL_MAPPINGS];
    uint32_t KernelMappingCount;
    PAGXKMD_HEAP_RUNTIME HeapRuntime;

    /* GFX/GFX1 owns a distinct ASC/mailbox instance from the display
     * driver's DCP RTKit instance. The shared runtime is source reuse only;
     * this device context owns all live GPU transport state. */
    struct ntasi_asc_transport AscTransport;
    struct ntasi_agx_rtkit_transport RtkitTransport;
    struct ntasi_agx_rtkit_dva_allocator RtkitDvaAllocator;
    WDFSPINLOCK RtkitDvaLock;
    PUCHAR AscCpuBase;
    SIZE_T AscCpuLength;
    PUCHAR AscMailboxBase;
    SIZE_T AscMailboxLength;
    PUCHAR SgxBase;
    SIZE_T SgxLength;
    PUCHAR PmgrBase;
    SIZE_T PmgrLength;
    PVOID UatTtbatBase;
    SIZE_T UatTtbatLength;
    PVOID KernelTtbr1Va;
    SIZE_T KernelTtbr1Length;
    PVOID UatHandoffBase;
    SIZE_T UatHandoffLength;
    PVOID HwDataABase;
    SIZE_T HwDataALength;
    PVOID HwDataBBase;
    SIZE_T HwDataBLength;
    PVOID HwGlobalsBase;
    SIZE_T HwGlobalsLength;
    const struct ntasi_asc_hw *AscHw;
    BOOLEAN AscCpuStarted;
    BOOLEAN RtkitInitialized;

    struct ntasi_agx_initdata_g14x_v13_5_plan InitdataPlan;
    struct ntasi_agx_initdata_g14x_v13_5_addresses InitdataAddresses;
    AGXKMD_INITDATA_ALLOCATION
        InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_COUNT];
    uint32_t InitdataAllocationCount;
    BOOLEAN InitdataGraphReady;
    BOOLEAN InitdataPublishedToFirmware;

    /* HwDataB.io_mappings register apertures plus the SGX SRAM, mapped into
     * IOVA_KERN_MMIO_RANGE by AgxkmdInitdataIoMappingsPopulate() and torn
     * down by AgxkmdMmioMappingsRelease() alongside the initdata graph.
     * One record per io_mappings entry (all of an entry's banks are one
     * VA-contiguous UAT mutation) and one for the SRAM. */
    AGXKMD_MMIO_MAPPING MmioMappings[NTASI_AGX_IOMAP_MAX_ENTRIES + 1u];
    uint32_t MmioMappingCount;
    /* Current Asahi treats DeviceControl Initialize consumption as
     * asynchronous with respect to GPU-manager initialization.  Keep the
     * exact ring token explicit so the interrupt/timer/submission paths can
     * observe it without making D0Entry busy-wait for firmware. */
    volatile LONG DeviceControlInitPending;
    uint32_t DeviceControlInitExpected;

    /* Live identity is read from the powered SGX aperture. Maximum frequency
     * remains a separate ADT/ACPI fact; GET_PARAMS becomes measured only
     * after both inputs have passed their independent validators. */
    struct agxkmd_t6020_id_registers GpuIdRegisters;
    struct ntasi_kmd_uapi_params_global MeasuredParams;
    uint32_t MaxFrequencyKHz;
    BOOLEAN GpuIdentityValid;
    BOOLEAN MaxFrequencyValid;
    BOOLEAN MeasuredParamsValid;

    /* Source-pinned T6020 GPX/AFR/GFX dependency state. PMGR is a validated
     * subrange of SGX, never a second overlapping Windows resource. */
    struct apple_pmgr_gpu_power GpuPower;
    /* Forensic record of the LAST AgxkmdPowerUp attempt. Read by nothing
     * except the start telemetry publisher; it exists because
     * AgxkmdPmgrStatus() collapses five distinct BLOCKED sites onto one
     * NTSTATUS and a stage-10 failure is otherwise unnameable from the
     * desktop. See AppleAgxGpuTelemetry.h "v1 -> v2". */
    struct apple_pmgr_gpu_trace GpuPowerTrace;

    /* Firmware/RTKit/UAT state. PMGR ownership is explicit above; firmware
     * endpoint state, live completion and recovery remain hardware gates. */
    BOOLEAN FirmwareBooted; /* FALSE until measured RTKit/initdata boot succeeds */
    BOOLEAN HardwarePresent; /* set from ACPI/ADT match in AddDevice; never
                               * TRUE on this host */

    /* Published to PLUGPLAY_REGKEY_DRIVER on every PrepareHardware/D0Entry
     * exit. See AppleAgxGpuTelemetry.h. */
    struct apple_agx_gpu_start_telemetry_v1 StartTelemetry;
    /* First completion failure is retained even when firmware recovery later
     * clears CompletionPathPoisoned. Claimed is separate from the record's
     * generation/valid tail so no competing writer can expose half a record. */
    volatile LONG CompletionFailureClaimed;
    struct apple_agx_gpu_completion_failure_v1 CompletionFailureTelemetry;
    /* Separate first-wins breakdown of the prepare/apply/drain-advance group.
     * Keeping it independent preserves the frozen completion-failure record. */
    volatile LONG CompletionApplyFailureClaimed;
    struct apple_agx_gpu_completion_apply_failure_v1
        CompletionApplyFailureTelemetry;
} AGXKMD_DEVICE_CONTEXT, *PAGXKMD_DEVICE_CONTEXT;

uint32_t
AgxkmdDiagWriteBoUserMapping(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t BoHandle,
                             uint64_t BoOffset, const void *In, SIZE_T Bytes);

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AGXKMD_DEVICE_CONTEXT, AgxkmdGetDeviceContext)

typedef struct _AGXKMD_ASYNC_SUBMISSION_CONTEXT {
    PAGXKMD_DEVICE_CONTEXT Dev;
    WDFREQUEST Request;
    struct ntasi_kmd_uapi_submit Args;
    struct ntasi_kmd_uapi_sync Syncs[2 * AGXKMD_MAX_SYNCS_PER_SUBMIT];
    PVOID CmdbufKernel;
    struct ntasi_agx_submit_plan *Plan;
    struct agxkmd_async_accept_result Async;
    struct ntasi_kmd_syncobj_output_transaction OutputTransactionScratch;
    struct ntasi_agx_submission_user_timestamps
        UserTimestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    struct ntasi_agx_timestamp_reference
        TimestampRefs[AGXKMD_ASYNC_MAX_TIMESTAMP_REFS];
    uint64_t TimestampOwnerId;
    /* Published by the worker while AsyncWorkerLock still excludes the
     * completion tail; completion takes that same lock before lookup. */
    uint64_t HardwareToken;
    uint32_t TimestampRefCount;
    uint32_t RegistrySlot;
    BOOLEAN OutputsTerminated;
    BOOLEAN AliasesTerminated;
    BOOLEAN SchedulerTerminated;
    BOOLEAN CleanupPending;
    BOOLEAN RequestArmed;
    BOOLEAN RequestCompleted;
    BOOLEAN HardwarePublished;
    volatile LONG CancelState;
    NTSTATUS TerminalStatus;
} AGXKMD_ASYNC_SUBMISSION_CONTEXT, *PAGXKMD_ASYNC_SUBMISSION_CONTEXT;

typedef struct _AGXKMD_ASYNC_REQUEST_CONTEXT {
    PAGXKMD_DEVICE_CONTEXT Dev;
    PAGXKMD_ASYNC_SUBMISSION_CONTEXT Submission;
    uint64_t SyncWaitToken;
    volatile LONG SyncWaitClaim;
    volatile LONG RequestKind;
    volatile LONG StopRequested;
    volatile LONG StopCompletionClaim;
} AGXKMD_ASYNC_REQUEST_CONTEXT, *PAGXKMD_ASYNC_REQUEST_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
    AGXKMD_ASYNC_REQUEST_CONTEXT, AgxkmdGetAsyncRequestContext)

/*
 * Per-file-object context (one per open handle to \\.\AGXKMD, i.e. one per
 * UMD "device fd" -- mirrors the DRM file-private-data idiom the pinned
 * uapi assumes: closing the handle must tear down everything that handle
 * owns, exactly as `close(2)` on a DRM render node does). OUR DESIGN: the
 * pinned uapi (kmd_uapi.h) is silent on per-handle ownership because on
 * Linux that's DRM core's job, not the driver's; a Windows KMD must do it
 * itself.
 */
typedef struct _AGXKMD_FILE_CONTEXT {
    WDFDEVICE WdfDevice;
    uint64_t TimestampOwnerId;

    /* The default device queue is deliberately parallel across clients.
     * Serialize requests belonging to one DRM-file-equivalent handle so its
     * ownership vectors and dependent VM/BO/queue teardown cannot race. */
    WDFWAITLOCK OperationLock;

    /* Handles/ids this file object has created, for EvtFileClose cleanup.
     * OUR DESIGN, bounded like the portable tables (no malloc in this
     * skeleton) -- a real driver would use a growable per-file table. */
    uint32_t OwnedVmIds[AGXKMD_MAX_VMS];
    uint32_t OwnedVmCount;
    uint32_t OwnedBoHandles[AGXKMD_MAX_BOS];
    uint32_t OwnedBoCount;
    uint32_t OwnedQueueIds[AGXKMD_MAX_QUEUES];
    uint32_t OwnedQueueCount;
    uint32_t OwnedSyncHandles[NTASI_KMD_SYNCOBJ_MAX_OBJECTS];
    uint32_t OwnedSyncCount;
} AGXKMD_FILE_CONTEXT, *PAGXKMD_FILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AGXKMD_FILE_CONTEXT, AgxkmdGetFileContext)

/* ---- driver.c ---- */
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD AgxkmdEvtDeviceAdd;

/* ---- device.c ---- */
NTSTATUS AgxkmdCreateDevice(PWDFDEVICE_INIT DeviceInit);
EVT_WDF_DEVICE_PREPARE_HARDWARE AgxkmdEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE AgxkmdEvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY AgxkmdEvtDeviceD0Entry;
/* Runs only after KMDF's own PowerD0StartingConnectInterrupt succeeded, so
 * reaching it is positive proof that IoConnectInterruptEx accepted the
 * mailbox interrupt. It exists purely to stamp that fact into the start
 * telemetry record. */
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED
    AgxkmdEvtDeviceD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT AgxkmdEvtDeviceD0Exit;
EVT_WDF_DEVICE_FILE_CREATE AgxkmdEvtFileCreate;
EVT_WDF_FILE_CLOSE AgxkmdEvtFileClose;
BOOLEAN AgxkmdFileOwnsVm(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t VmId);
BOOLEAN AgxkmdFileOwnsBo(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t Handle);
BOOLEAN AgxkmdFileOwnsQueue(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t QueueId);
BOOLEAN AgxkmdFileOwnsSync(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t Handle);

/* ---- ioctl.c: dispatch ---- */
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL AgxkmdEvtIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_STOP AgxkmdEvtIoStop;
EVT_WDF_IO_QUEUE_IO_RESUME AgxkmdEvtIoResume;

/* Copies `size` bytes from a caller-supplied user-mode VA embedded inside an
 * already-validated ioctl struct (e.g. drm_asahi_vm_bind::userptr,
 * drm_asahi_submit::cmdbuf/syncs, drm_asahi_get_params::pointer) into a
 * kernel buffer, or the reverse. This is genuine, real (non-TODO_GPU)
 * kernel-mode plumbing -- it touches only user memory via
 * ProbeForRead/ProbeForWrite + a guarded copy, never GPU MMIO or firmware
 * state -- implemented here as the WDK-shaped call sequence a real build
 * would use (ProbeForRead/Write + RtlCopyMemory inside a
 * try/except(EXCEPTION_EXECUTE_HANDLER) block, exactly as any kernel ioctl
 * handler marshals an out-of-line user array). See README.md "Memory ->
 * User-buffer marshalling".
 */
NTSTATUS AgxkmdCopyInFromUser(_In_ PVOID UserVa, _Out_writes_bytes_(Size) PVOID KernelBuf,
                               _In_ SIZE_T Size);
NTSTATUS AgxkmdCopyOutToUser(_In_ PVOID UserVa, _In_reads_bytes_(Size) PVOID KernelBuf,
                              _In_ SIZE_T Size);

/* Maps a portable `enum agxkmd_status` (../portable/agxkmd_objtable.h) onto
 * the nearest NTSTATUS, one place, so every ioctl_*.c handler reports the
 * same status for the same object-table outcome. */
NTSTATUS AgxkmdNtStatusFromObjStatus(int ObjStatus);

/* ---- ioctl_params.c ---- */
NTSTATUS AgxkmdIoctlGetParams(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                               WDFREQUEST Request);
NTSTATUS AgxkmdIoctlGetTime(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                             WDFREQUEST Request);
NTSTATUS AgxkmdParamsMeasureIdentity(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdParamsSetMaxFrequency(PAGXKMD_DEVICE_CONTEXT Dev,
                                      uint32_t MaxFrequencyKHz);

/* ---- acpi.c ---- */
NTSTATUS AgxkmdAcpiReadMaxFrequency(_In_ WDFDEVICE Device,
                                     _Out_ uint32_t *MaxFrequencyKHz);
/*
 * ntasp,preboot-handoff-present. DIAGNOSTIC ONLY -- a failure here must
 * never fail the start, because the driver's own calibration validator
 * inspects the actual bytes and would catch a firmware that lied. Returns
 * STATUS_NOT_FOUND when the property is absent, which means "unknown", not
 * "placeholders".
 */
NTSTATUS AgxkmdAcpiReadPrebootHandoffPresent(_In_ WDFDEVICE Device,
                                              _Out_ uint32_t *Present);

/* ---- ioctl_vm.c ---- */
NTSTATUS AgxkmdIoctlVmCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                              WDFREQUEST Request);
NTSTATUS AgxkmdIoctlVmDestroy(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                               WDFREQUEST Request);
NTSTATUS AgxkmdIoctlVmBind(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                            WDFREQUEST Request);

/* ---- ioctl_gem.c ---- */
NTSTATUS AgxkmdIoctlGemCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                               WDFREQUEST Request);
NTSTATUS AgxkmdIoctlGemMmapOffset(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                   WDFREQUEST Request);
NTSTATUS AgxkmdIoctlGemBindObject(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                   WDFREQUEST Request);
NTSTATUS AgxkmdIoctlGemClose(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                              WDFREQUEST Request);
NTSTATUS AgxkmdIoctlGemMmap(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                             WDFREQUEST Request);
NTSTATUS AgxkmdIoctlGemMunmap(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                               WDFREQUEST Request);
NTSTATUS AgxkmdBoReleaseBacking(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle);
/* Idempotent close-time pair: backing release and object-table close share
 * BoLock, and a retry can finish the object close after backing is gone. */
NTSTATUS AgxkmdBoReleaseAndClose(PAGXKMD_DEVICE_CONTEXT Dev,
                                  uint32_t Handle);
NTSTATUS AgxkmdBoGetUatPagePa(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle,
                               uint64_t Offset, uint64_t *OutPa);
NTSTATUS AgxkmdBoFinalizeDeferredClose(PAGXKMD_DEVICE_CONTEXT Dev,
                                        uint32_t Handle);

/* ---- timestamp_object.c: context-0 timestamp BO/UAT lifetime ---- */
NTSTATUS AgxkmdTimestampBind(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                              uint32_t BoHandle, uint64_t BoSize,
                              uint64_t Offset, uint64_t Range,
                              uint32_t *ObjectHandle);
NTSTATUS AgxkmdTimestampUnbind(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                                uint32_t ObjectHandle);
NTSTATUS AgxkmdTimestampResolve(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId,
                                 uint32_t ObjectHandle, uint64_t Offset,
                                 uint64_t *Dva);
NTSTATUS AgxkmdTimestampRetain(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId, uint32_t ObjectHandle,
    struct ntasi_agx_timestamp_reference *Reference);
NTSTATUS AgxkmdTimestampRelease(
    PAGXKMD_DEVICE_CONTEXT Dev,
    struct ntasi_agx_timestamp_reference *Reference);
NTSTATUS AgxkmdTimestampOwnerCleanup(PAGXKMD_DEVICE_CONTEXT Dev,
                                      uint64_t OwnerId);
NTSTATUS AgxkmdTimestampBoReferenced(PAGXKMD_DEVICE_CONTEXT Dev,
                                      uint64_t OwnerId, uint32_t BoHandle,
                                      BOOLEAN *Referenced);
NTSTATUS AgxkmdTimestampPrepareBoClose(PAGXKMD_DEVICE_CONTEXT Dev,
                                        uint64_t OwnerId, uint32_t BoHandle,
                                        BOOLEAN *Deferred);

/* ---- ioctl_queue.c ---- */
NTSTATUS AgxkmdIoctlQueueCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                 WDFREQUEST Request);
NTSTATUS AgxkmdIoctlQueueDestroy(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                  WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSubmit(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                            WDFREQUEST Request);
VOID AgxkmdAsyncSubmissionKick(PAGXKMD_DEVICE_CONTEXT Dev);
BOOLEAN AgxkmdAsyncSubmissionPending(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdAsyncSubmissionCompleteHardware(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t HardwareToken,
    BOOLEAN Succeeded, enum ntasi_agx_queue_fault Fault,
    NTSTATUS OutcomeStatus);
/* AsyncWorkerLock is already held by the Event-channel completion boundary. */
NTSTATUS AgxkmdAsyncSubmissionCompleteHardwareLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t HardwareToken,
    BOOLEAN Succeeded, enum ntasi_agx_queue_fault Fault,
    NTSTATUS OutcomeStatus);
NTSTATUS AgxkmdAsyncSubmissionRecoverPreparedLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t HardwareToken,
    BOOLEAN PromoteHardwareOutcome, NTSTATUS OutcomeStatus);
/* Called only at PASSIVE_LEVEL.  The close-owner operation serializes with
 * publication using AsyncWorkerLock: WAITING/READY work is canceled, while an
 * irreversible hardware publication is reported BUSY and retained. */
NTSTATUS AgxkmdAsyncSubmissionCloseOwner(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId);
BOOLEAN AgxkmdAsyncSubmissionOwnerPending(
    PAGXKMD_DEVICE_CONTEXT Dev, uint64_t OwnerId);
/* Recovery-only cleanup. Caller holds QueueLock (and AsyncWorkerLock when
 * racing hardware completion) so retained PREPARED aliases cannot change. */
NTSTATUS AgxkmdSubmissionAbortPreparedLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Slot);
EVT_WDF_WORKITEM AgxkmdEvtSubmissionWorkItem;
EVT_WDF_REQUEST_CANCEL AgxkmdEvtAsyncSubmitCancel;

/* ---- device.c: WDF-file-independent deferred teardown ---- */
VOID AgxkmdDeferredFileCleanupKick(PAGXKMD_DEVICE_CONTEXT Dev);
BOOLEAN AgxkmdDeferredFileCleanupPending(PAGXKMD_DEVICE_CONTEXT Dev);
EVT_WDF_WORKITEM AgxkmdEvtDeferredFileCleanupWorkItem;

/* ---- sync_wait.c: cancellable pending DRM syncobj waits ---- */
NTSTATUS AgxkmdSyncWaitPendLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, WDFREQUEST Request, uint32_t WaiterId,
    enum ntasi_agx_sync_wait_kind Kind, BOOLEAN WaitAll,
    uint64_t DeadlineNanoseconds, BOOLEAN *OutStartTimer);
VOID AgxkmdSyncWaitService(PAGXKMD_DEVICE_CONTEXT Dev);
VOID AgxkmdSyncWaitStartTimer(PAGXKMD_DEVICE_CONTEXT Dev);
BOOLEAN AgxkmdSyncWaitStop(WDFREQUEST Request, BOOLEAN Requeue);
EVT_WDF_REQUEST_CANCEL AgxkmdEvtSyncWaitCancel;
EVT_WDF_TIMER AgxkmdEvtSyncWaitTimer;

/* ---- ioctl_sync.c ---- */
VOID AgxkmdReapDeferredSyncDestroys(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdIoctlSyncobjCreate(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                   WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjDestroy(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                    WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjSignal(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                   WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjReset(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                  WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjTimelineSignal(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                           WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjTimelineWait(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                         WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjWait(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                 WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjQuery(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                  WDFREQUEST Request);
NTSTATUS AgxkmdIoctlSyncobjTransfer(PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx,
                                     WDFREQUEST Request);

/* ---- firmware.c: RTKit boot, initdata, GFX/GFX1 dual-role handshake ---- */
NTSTATUS AgxkmdFirmwareBoot(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdFirmwareObserveDeviceControlInitialize(
    PAGXKMD_DEVICE_CONTEXT Dev);
/* One nonblocking direct AppleAscCore attempt for Asahi's per-operation
 * KickFW. STATUS_IO_TIMEOUT proves no A2I mailbox write occurred. */
NTSTATUS AgxkmdFirmwareKickSubmissionOperation(
    PAGXKMD_DEVICE_CONTEXT Dev);
VOID AgxkmdFirmwareShutdown(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdRtkitPlatformInitialize(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdRtkitPlatformStartAsc(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdRtkitPlatformShutdown(PAGXKMD_DEVICE_CONTEXT Dev,
                                      BOOLEAN Sleep);

/* ---- uat.c: per-VM UAT context (TTBAT slot, PTE writes, TLBI/handoff) ---- */
NTSTATUS AgxkmdUatContextCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint64_t KernelStart,
                                 uint64_t KernelEnd);
NTSTATUS AgxkmdUatContextDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId);
NTSTATUS AgxkmdUatBind(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                        const struct ntasi_kmd_uapi_gem_bind_op *Op);
NTSTATUS AgxkmdUatBindBatch(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                             const struct ntasi_kmd_uapi_gem_bind_op *Ops,
                             uint32_t Count);
VOID AgxkmdUatTlbiAsid(uint32_t VmId);
/* Read-only translation diagnostic; see agxkmd_diag.h. Never mutates page
 * tables or firmware state, so it is safe against a live device. */
NTSTATUS AgxkmdUatDiagQuery(PAGXKMD_DEVICE_CONTEXT Dev,
                             struct agxkmd_diag_uat_query *Query);
/* Read-only last-submission diagnostic; see kmd_diag.h. */
NTSTATUS AgxkmdSubmitDiagQuery(PAGXKMD_DEVICE_CONTEXT Dev,
                                struct agxkmd_diag_submit_query *Query);
NTSTATUS AgxkmdUatPublishAll(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdUatKernelInitialize(PAGXKMD_DEVICE_CONTEXT Dev,
                                    PVOID Ttbr1Va, uint64_t Ttbr1Pa,
                                    SIZE_T Ttbr1Size);
NTSTATUS AgxkmdUatKernelShutdown(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdUatKernelMapPages(PAGXKMD_DEVICE_CONTEXT Dev,
                                  uint64_t DeviceAddress,
                                  const uint64_t *PhysicalPages,
                                  SIZE_T PageCount,
                                  AGXKMD_UAT_KERNEL_PROTECTION Protection);
NTSTATUS AgxkmdUatKernelUnmapPages(PAGXKMD_DEVICE_CONTEXT Dev,
                                    uint64_t DeviceAddress,
                                    SIZE_T PageCount);
NTSTATUS AgxkmdUatVmMapPages(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    uint64_t DeviceAddress,
    const uint64_t *PhysicalPages,
    SIZE_T PageCount,
    enum ntasi_agx_vm_heap_access Access);
NTSTATUS AgxkmdUatVmUnmapPages(PAGXKMD_DEVICE_CONTEXT Dev,
                                uint32_t VmId,
                                uint64_t DeviceAddress,
                                SIZE_T PageCount);

/* ---- rtkit.c: shared cached/noncached 16-KiB kernel backing ---- */
NTSTATUS AgxkmdKernelPagesAllocate(SIZE_T Size, BOOLEAN Cached,
                                    PAGXKMD_KERNEL_ALLOCATION Allocation);
VOID AgxkmdKernelPagesRelease(PAGXKMD_KERNEL_ALLOCATION Allocation);

/* ---- heap.c: exact Asahi global heaps + Windows backing/UAT ownership ---- */
NTSTATUS AgxkmdHeapRuntimeInitialize(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdHeapRuntimeShutdown(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdHeapTransactionPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const AGXKMD_HEAP_ALLOCATION_SPEC *Specs,
    uint32_t Count,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared);
/* Converts the host-tested per-command global role plan to the exact Windows
 * heap transaction. Allocation and CPU-address arrays retain plan order. */
NTSTATUS AgxkmdSubmissionGlobalPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_submission_memory_plan *Plan,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdQueueGlobalPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_memory_plan *Plan,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdHeapTransactionAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdHeapTransactionPublish(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdHeapTransactionRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdHeapTransactionDiscardUnobserved(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdHeapAllocationRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_transaction_allocation *Allocation);
NTSTATUS AgxkmdHeapAllocationFlush(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_transaction_allocation *Allocation);
NTSTATUS AgxkmdHeapAllocationInvalidate(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_transaction_allocation *Allocation);
NTSTATUS AgxkmdHeapGarbageSnapshot(
    PAGXKMD_DEVICE_CONTEXT Dev,
    struct ntasi_agx_heap_garbage_snapshot *Snapshot);
NTSTATUS AgxkmdHeapGarbageCollect(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_heap_garbage_snapshot *Snapshot);

/* ---- vm_heap.c: exact two-class per-VM heaps + selected-ASID backing ---- */
NTSTATUS AgxkmdVmHeapRuntimeInitialize(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    uint64_t KernelStart,
    uint64_t KernelEnd);
NTSTATUS AgxkmdVmHeapRuntimeShutdown(PAGXKMD_DEVICE_CONTEXT Dev,
                                      uint32_t VmId);
NTSTATUS AgxkmdVmHeapTransactionPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_submission_memory_plan *Plan,
    enum ntasi_agx_submission_memory_lifetime Lifetime,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdQueueVmHeapPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_queue_memory_plan *Plan,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdQueueVmHeapGrowthPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    uint16_t FirstBlock,
    uint64_t Size,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdVmHeapTransactionAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdVmHeapTransactionPublish(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdVmHeapTransactionRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared);
NTSTATUS AgxkmdVmHeapAllocationRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_vm_heap_transaction_allocation *Allocation);
NTSTATUS AgxkmdVmHeapAllocationResolve(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_vm_heap_transaction_allocation *Allocation,
    PVOID *CpuAddress);
NTSTATUS AgxkmdVmHeapAllocationFlush(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    const struct ntasi_agx_vm_heap_transaction_allocation *Allocation);
NTSTATUS AgxkmdVmHeapTransactionDetachSingle(
    PAGXKMD_VM_HEAP_PREPARED_TRANSACTION Prepared,
    uint8_t ExpectedLifetime,
    struct ntasi_agx_vm_heap_transaction_allocation *Allocation);

/* ---- queue_memory.c: unpublished persistent Queue/Buffer composition ---- */
NTSTATUS AgxkmdQueueMemoryPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t QueueId,
    uint32_t VmId,
    uint32_t Priority,
    uint64_t UscExecBase,
    PAGXKMD_QUEUE_MEMORY_RUNTIME *OutRuntime);
/* A failed prepare normally leaves OutRuntime NULL. If fail-safe transaction
 * cleanup itself fails, ownership is returned non-NULL and the caller must
 * retry Abort + Release rather than dropping the token records. */
NTSTATUS AgxkmdQueueMemoryPublish(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdQueueMemoryAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdQueueMemoryRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
VOID AgxkmdQueueMemoryMarkFirmwareObserved(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
/* Snapshot firmware-mutated GpuContextData bytes immediately before the first
 * DestroyContext pack and return the retained transaction used by deferred
 * close retries. QueueLock is held by the caller. */
NTSTATUS AgxkmdQueueMemoryContextDestroySnapshot(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_destroy_context *OutContext,
    struct ntasi_agx_devctrl_destroy_transaction **OutTransaction,
    BOOLEAN *OutRequired);
NTSTATUS AgxkmdQueueMemoryCollectContextGarbage(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdQueueMemoryMarkContextDestroyed(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdQueueMemoryRelease(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
/* Caller serializes these operations with the queue submission lock. */
uint64_t AgxkmdQueueMemoryTpcCurrentSize(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdQueueMemoryTpcPrepare(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint64_t SubmissionToken,
    uint64_t RequiredSize,
    const struct ntasi_agx_vm_heap_transaction_allocation *NewAllocation,
    struct ntasi_agx_vm_heap_transaction_allocation *SelectedAllocation);
NTSTATUS AgxkmdQueueMemoryTpcAbort(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint64_t SubmissionToken);
NTSTATUS AgxkmdQueueMemoryTpcPublish(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint64_t SubmissionToken);
NTSTATUS AgxkmdQueueMemoryTpcComplete(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint64_t SubmissionToken);
NTSTATUS AgxkmdQueueMemoryTpcCollect(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
/* Read-only: will this submission need a vertex-pipe InitBuffer entry? The
 * reservation is sized before the memory prepare can decide, and reserving the
 * wrong count makes validate_topology refuse the submission outright. See the
 * definition in queue_memory.c. */
NTSTATUS AgxkmdQueueMemoryPredictInitBuffer(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t RequiredBlocks,
    BOOLEAN *OutNeed);

NTSTATUS AgxkmdQueueMemorySceneBegin(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t *Slot,
    BOOLEAN *Rebind);
NTSTATUS AgxkmdQueueMemorySceneComplete(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t Slot);
NTSTATUS AgxkmdQueueMemorySceneInvalidate(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
/* The notifier threshold's CPU mapping; the submission path raises it once
 * per submission before the doorbell. See agx_notifier_threshold.h. */
NTSTATUS AgxkmdQueueMemoryNotifierThreshold(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime, uint8_t **OutData, SIZE_T *OutSize);

/*
 * Read-only diag sample of the queue's firmware-visible progress state:
 * per-pipe workqueue ring cursors (gpu_doneptr/gpu_rptr/cpu_wptr), the
 * notifier threshold VALUE, and the notifier's generation/cur_count.
 * Caller holds QueueLock (the same lock that keeps the queue-memory
 * runtime alive). Fields whose backing could not be read keep their
 * sampled bit clear -- never reported as zero. See kmd_diag.h v5.
 */
typedef struct _AGXKMD_QUEUE_MEMORY_DIAG_SAMPLE {
    uint32_t WqSampled; /* bit pipe */
    uint32_t WqGpuDoneptr[3];
    uint32_t WqGpuRptr[3];
    uint32_t WqCpuWptr[3];
    uint32_t NotifierSampled; /* bit0 threshold, bit1 notifier */
    uint64_t Threshold;
    uint32_t NotifierGeneration;
    uint32_t NotifierCurCount;
    /* v24: the persistent TVB Buffer's firmware-mutable state. These three
     * allocations live for the queue's lifetime, so unlike the per-submission
     * scene they are always safe to read. They are the only direct evidence of
     * whether the TA ever touched the tiled vertex buffer: gpu_counter /
     * gpu_page_ptr* / block_ctl.wptr / stats.max_pages are written by the
     * firmware, never by us. All zero after a submit == the TA never ran. */
    uint32_t BufSampled; /* bit0 info, bit1 block_ctl, bit2 stats */
    uint32_t BufGpuCounter;      /* Info +0x00 */
    int32_t  BufLastId;          /* Info +0x08 */
    int32_t  BufCurId;           /* Info +0x0c */
    uint32_t BufGpuCounter2;     /* Info +0x14 */
    uint32_t BufPageCount;       /* Info +0x2c */
    uint32_t BufBlockCount;      /* Info +0x34 */
    uint32_t BufLastPage;        /* Info +0x4c */
    uint32_t BufGpuPagePtr1;     /* Info +0x50 */
    uint32_t BufGpuPagePtr2;     /* Info +0x54 */
    uint32_t BufCtlTotal;        /* BlockControl +0x00 */
    uint32_t BufCtlWptr;         /* BlockControl +0x04 */
    uint32_t BufCtlUnk;          /* BlockControl +0x08 */
    uint32_t BufStatsMaxPages;   /* Stats +0x00 */
    uint32_t BufStatsMaxB;       /* Stats +0x04 */
    uint32_t BufStatsOverflow;   /* Stats +0x08 */
    uint32_t BufStatsGpuC;       /* Stats +0x0c */
    uint32_t BufStatsReset;      /* Stats +0x20 */
    /* v26: raw QueueInfo (0xb0 = 44 words) and RingState (7 stride-0x10
     * words) for the vertex and fragment pipes. The firmware-status words
     * (busy, unk_84_state, error_count, pending) live in here and have never
     * been observed during the stall. */
    uint64_t BmPageListDva;
    uint64_t BmBlockListDva;
    uint64_t BmTvbBlock0Dva;
    uint32_t QueueInfoSampled; /* bit pipe */
    uint32_t QueueInfoWords[2][44];
    uint32_t RingStateWords[2][7];
} AGXKMD_QUEUE_MEMORY_DIAG_SAMPLE, *PAGXKMD_QUEUE_MEMORY_DIAG_SAMPLE;
NTSTATUS AgxkmdQueueMemoryDiagSample(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    PAGXKMD_QUEUE_MEMORY_DIAG_SAMPLE Out);

NTSTATUS AgxkmdQueueMemorySubmissionResources(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_submission_queue_resources *Out);
/* Caller holds QueueLock while obtaining this view and throughout the whole
 * prepare/apply/publish/rollback/commit transaction. This returns bounded
 * views into exact retained backing and performs no firmware publication. */
NTSTATUS AgxkmdQueueMemoryRingLive(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_submission_ring_live *Out);
NTSTATUS AgxkmdQueueMemoryPublicationFlush(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint8_t PipeMask,
    BOOLEAN RingStates);
NTSTATUS AgxkmdQueueMemoryBindGeneration(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t QueueGeneration);
/* QueueLock covers retain against queue destroy. The completion reference is
 * released only after passive retirement has made its final QueueMemory use. */
NTSTATUS AgxkmdQueueMemoryCompletionRetain(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdQueueMemoryCompletionRelease(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);
/* Caller holds the queue submission lock. Failed later materialization may
 * leave a harmless gap, matching Linux Asahi's monotonic counter contract. */
NTSTATUS AgxkmdQueueMemoryCounterReserve(
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t Count,
    uint64_t *Base);
NTSTATUS AgxkmdQueueMemoryEnsureTvb(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime,
    uint32_t RequiredBlocks,
    BOOLEAN *Grew);

/* ---- event_memory.c: device-global 128-slot driver/FW stamp arrays ---- */
NTSTATUS AgxkmdEventMemoryPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME *OutRuntime);
NTSTATUS AgxkmdEventMemoryPublish(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdEventMemoryAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdEventMemoryRetire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdEventMemoryRelease(
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdEventMemorySlotQuery(
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
    uint32_t Slot,
    struct ntasi_agx_event_slot_addresses *Out);
NTSTATUS AgxkmdEventMemoryConfig(
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_event_backing_config *Out);
NTSTATUS AgxkmdEventMemoryPrepareFirmwareRead(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_event_drain_buffer *Out);
/* The SHARED stamp array -- the one firmware writes driver-visible
 * completion values into (Asahi event.rs:155,161). This, not the private
 * array above, is what the event drain's observed_stamp reads must use. */
NTSTATUS AgxkmdEventMemoryPrepareCompletionRead(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME Runtime,
    struct ntasi_agx_event_drain_buffer *Out);

/* ---- recovery.c: firmware Fault/Timeout and ChannelError recovery ---- */

/*
 * Telemetry from one recovery attempt. `halt_count` is reported, never used as
 * a success criterion: whether firmware bumps it on halt or on resume is not
 * established by any source this driver cites, so it stays observational.
 */
typedef struct _AGXKMD_RECOVERY_REPORT {
    uint64_t HaltCountAtEntry;
    uint64_t HaltCountAtExit;
    uint32_t HaltedAtEntry;
    uint32_t PollCount;
    BOOLEAN Succeeded;
} AGXKMD_RECOVERY_REPORT, *PAGXKMD_RECOVERY_REPORT;

/*
 * Attempt the Fault/Timeout halt/resume handshake. PASSIVE_LEVEL only.
 * STATUS_SUCCESS means the resume store was published, not that the GPU is
 * proven healthy. `Report` may be NULL.
 */
NTSTATUS AgxkmdRecoveryHaltResume(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_RECOVERY_REPORT Report);

/* Queue close calls this with QueueLock held before QueueMemory retirement.
 * It is a no-op for never-observed queues; otherwise success means the
 * DeviceControl rptr acknowledged the retained DestroyContext transaction. */
NTSTATUS AgxkmdRecoveryDestroyContext(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME Runtime);

/* Send or resume Asahi's context-free DestroyContext cache-flush sentinel.
 * QueueLock and PASSIVE_LEVEL are required. Success means the acknowledged
 * pre-command private/GPU-RO garbage prefix was collected. */
NTSTATUS AgxkmdRecoveryFlushFirmwareCache(
    PAGXKMD_DEVICE_CONTEXT Dev);

/*
 * Send Asahi's DeviceControlMsg::RecoverChannel for the exact event owner.
 * PASSIVE_LEVEL only; the caller must hold the submission boundary so the
 * private DeviceControl ring has one producer. STATUS_SUCCESS means firmware
 * consumed the command, not that the failed queue is reusable.
 */
NTSTATUS AgxkmdRecoveryRecoverChannel(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t PipeType,
    uint64_t WorkQueueDva,
    uint32_t EventValue);

/* ---- submission_memory.c: unpublished per-submit allocation composite ---- */
NTSTATUS AgxkmdSubmissionMemoryPrepare(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_QUEUE_MEMORY_RUNTIME QueueMemory,
    uint32_t VmId,
    uint64_t SubmissionToken,
    const struct ntasi_agx_submit_plan *SubmitPlan,
    const struct ntasi_agx_submission_memory_options *Options,
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME *OutRuntime);
NTSTATUS AgxkmdSubmissionMemoryAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdSubmissionMemoryMaterialize(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_EVENT_MEMORY_RUNTIME EventMemory,
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    const struct ntasi_agx_submit_plan *SubmitPlan,
    const struct ntasi_agx_queue_reservation *Reservation,
    const struct ntasi_agx_submission_user_timestamps *UserTimestamps);
/* Publishes only heap/UAT ownership and cache-coherent serialized bytes.
 * It does not write a ring, arm a sync, send a pipe message, or doorbell. */
NTSTATUS AgxkmdSubmissionMemoryPublishBacking(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime);
NTSTATUS AgxkmdSubmissionMemoryResult(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    const struct ntasi_agx_submission_materialized **Out);
NTSTATUS AgxkmdSubmissionMemoryShadowRing(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    const struct ntasi_agx_submission_shadow_ring **Out);
/* Moves published backing into a compact pre-arm completion owner. The
 * source runtime becomes releasable; no ring or sync becomes visible. */
NTSTATUS AgxkmdSubmissionMemoryDetachCompletion(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME *OutCompletion);
NTSTATUS AgxkmdSubmissionCompletionView(
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    const struct ntasi_agx_submission_materialized **OutMaterialized,
    const struct ntasi_agx_submission_shadow_ring **OutShadowRing);
NTSTATUS AgxkmdSubmissionCompletionToken(
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint64_t *OutToken);
/* Asahi-equivalent Globals.pending_submissions + KickFW retained operation.
 * Each acquire call is one nonblocking start attempt: mailbox FULL retains
 * the single increment for retry. Release is idempotent after abort/terminal
 * retirement and decrements exactly once when ownership was acquired. */
NTSTATUS AgxkmdSubmissionCompletionOperationAcquire(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion);
NTSTATUS AgxkmdSubmissionCompletionOperationRelease(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion);
NTSTATUS AgxkmdSubmissionCompletionAbort(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion);
NTSTATUS AgxkmdSubmissionCompletionRelease(
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion);
NTSTATUS AgxkmdSubmissionMemoryRelease(
    PAGXKMD_SUBMISSION_MEMORY_RUNTIME Runtime);

/* Pre-arm platform owner registration and atomic queue/sync arm. These APIs
 * do not publish a live ring, pipe message, or doorbell. */
NTSTATUS AgxkmdCompletionOwnerRegister(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_reservation *Reservation,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint32_t *OutOwnerSlot);
NTSTATUS AgxkmdCompletionOwnerAbort(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion);
NTSTATUS AgxkmdCompletionOwnerArm(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    uint32_t QueueId, uint32_t QueueGeneration,
    const struct ntasi_kmd_syncobj_output *Outputs, uint32_t OutputCount);
/* Async acceptance already retained these exact output syncs. Validate that
 * immutable queue image, then arm queue+owner without retaining twice. */
NTSTATUS AgxkmdCompletionOwnerArmRetained(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    uint32_t QueueId, uint32_t QueueGeneration,
    const struct ntasi_agx_queue_sync *Outputs, uint32_t OutputCount);
NTSTATUS AgxkmdCompletionOwnerQueryArmed(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t OwnerSlot, uint64_t Token,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion, BOOLEAN *OutArmed);

/* Source-pinned publication transaction. The completion owner must already be
 * ARMED. Stage is reversible and performs no transport I/O. Commit calls the
 * direct AppleAscCore send path at endpoint 0x21. OutIrreversible is TRUE iff
 * accepted/uncertain firmware visibility consumed the runtime; FALSE retains
 * it for exact rollback (only a first direct SEND_TIMEOUT authorizes that).
 * The current worker cannot retain an ARMED request for later mailbox-space
 * retry, so that timeout is a bounded live bring-up stop gate: rollback is
 * followed by terminal queue fault and user-mode queue recreation. */
NTSTATUS AgxkmdSubmissionPublicationStagePreDoorbell(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_reservation *Reservation,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint32_t OwnerSlot,
    uint32_t Priority,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME *OutRuntime);
/* QueueLock is already held by SUBMIT/cleanup across these variants. */
NTSTATUS AgxkmdSubmissionPublicationStagePreDoorbellLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct ntasi_agx_queue_reservation *Reservation,
    PAGXKMD_SUBMISSION_COMPLETION_RUNTIME Completion,
    uint32_t OwnerSlot,
    uint32_t Priority,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME *OutRuntime);
/* QueueLock and SubmissionLock are both held from this call through the
 * immediately following ntasi_agx_queue_publish(). */
NTSTATUS AgxkmdSubmissionPublicationCommitTransportLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime,
    BOOLEAN *OutIrreversible);
NTSTATUS AgxkmdSubmissionPublicationRollback(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime);
NTSTATUS AgxkmdSubmissionPublicationRollbackLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime);
NTSTATUS AgxkmdSubmissionPublicationAbandonIrreversibleLocked(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_SUBMISSION_PUBLICATION_RUNTIME Runtime);
NTSTATUS AgxkmdCompletionDispatchNextOutcome(
    PAGXKMD_DEVICE_CONTEXT Dev, BOOLEAN *OutSucceeded,
    enum ntasi_agx_queue_fault *OutFault);
VOID AgxkmdCompletionRetirementKick(PAGXKMD_DEVICE_CONTEXT Dev);
BOOLEAN AgxkmdCompletionRetirementPending(PAGXKMD_DEVICE_CONTEXT Dev);

/* ---- submit.c: CommandQueueInfo/ring lifecycle + ring write & doorbell ---- */
NTSTATUS AgxkmdQueueHwCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId, uint32_t VmId,
                              uint32_t Priority, uint64_t UscExecBase);
NTSTATUS AgxkmdQueueHwDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId);
NTSTATUS AgxkmdQueuePersistentShutdown(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdSubmitEnqueue(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId,
                              const struct ntasi_kmd_uapi_submit *Args, PVOID CmdbufKernel,
                              const struct ntasi_kmd_uapi_sync *Syncs,
                              struct ntasi_agx_submit_plan *Plan,
                              const struct ntasi_agx_submission_user_timestamps
                                  UserTimestamps[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
                              volatile LONG *StopRequested,
                              uint64_t *OutHardwareToken,
                              BOOLEAN *OutOutputsTransferred);

/* ---- completion.c: event channel drain -> fence signal ---- */
/* DIRQL: MMIO-only I2A drain into Dev->MailboxRing, then queue the work
 * item. Never allocates, never maps, never touches RTKit state. */
EVT_WDF_INTERRUPT_ISR AgxkmdEvtInterruptIsr;
/* PASSIVE_LEVEL: replays Dev->MailboxRing through the RTKit runtime and the
 * Event channel. This is where every allocation and UAT mapping the RTKit
 * system-message path needs actually happens. */
EVT_WDF_INTERRUPT_WORKITEM AgxkmdEvtInterruptWorkItem;
EVT_WDF_WORKITEM AgxkmdEvtCompletionWorkItem;
/* Replay-window helpers shared with rtkit.c's ASC mailbox accessors. */
BOOLEAN AgxkmdMailboxRingPop(PAGXKMD_DEVICE_CONTEXT Dev,
                             struct ntasi_asc_message *Message);
VOID AgxkmdMailboxRingReset(PAGXKMD_DEVICE_CONTEXT Dev);
/* One guarded i2a_control status read for the diag query: is a message
 * sitting in the hardware FIFO undelivered? Consumes nothing. Returns an
 * AGXKMD_DIAG_MBX_* value; NOT_SAMPLED whenever the ISR's own readability
 * guards would refuse the read. */
uint32_t AgxkmdDiagMailboxPendingSample(PAGXKMD_DEVICE_CONTEXT Dev);

/* ---- telemetry.c: PLUGPLAY_REGKEY_DRIVER start record ---- */
VOID AgxkmdTelemetryInit(PAGXKMD_DEVICE_CONTEXT Dev);
VOID AgxkmdTelemetryRecordInterrupt(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor,
    ULONG MemoryCount, ULONG InterruptCount);
/*
 * Sample the three published calibration apertures and firmware's own
 * ntasp,preboot-handoff-present claim. Called once, from PrepareHardware,
 * after the eight mappings exist. Answers "were the calibration blobs all
 * zero?" by MEASUREMENT rather than by trusting _DSD.
 */
VOID AgxkmdTelemetryRecordHandoff(PAGXKMD_DEVICE_CONTEXT Dev,
                                  WDFDEVICE Device);
VOID AgxkmdTelemetryStage(PAGXKMD_DEVICE_CONTEXT Dev,
                          enum apple_agx_gpu_stage Stage, NTSTATUS Status);
VOID AgxkmdTelemetryD0EntryFailed(PAGXKMD_DEVICE_CONTEXT Dev,
                                  enum apple_agx_gpu_stage Stage,
                                  NTSTATUS Status);
VOID AgxkmdPublishStartTelemetry(PAGXKMD_DEVICE_CONTEXT Dev);
/* firmware.c: sample the four RX channel watermarks, the live DeviceControl
 * pointers, and the RTKit counters into the telemetry record. Read-only
 * over already-mapped shared uncached memory; callable at PASSIVE_LEVEL any
 * time after the initdata graph is live, including from the diag-query
 * ioctl after a workload run. */
VOID AgxkmdTelemetrySampleRxWatermarks(PAGXKMD_DEVICE_CONTEXT Dev);
VOID AgxkmdPublishFirstFailureTelemetry(PAGXKMD_DEVICE_CONTEXT Dev);
VOID AgxkmdPublishCompletionFailureTelemetry(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct apple_agx_gpu_completion_failure_v1 *Failure);
VOID AgxkmdPublishCompletionApplyFailureTelemetry(
    PAGXKMD_DEVICE_CONTEXT Dev,
    const struct apple_agx_gpu_completion_apply_failure_v1 *Failure);
/* ---- startguard.c: AgxMaxInitStage / AgxMaxFirmwareStep ---- */
/* Read both optional diagnostic gates. An unreadable registry means no cap;
 * persisted state never blocks a normal start. */
VOID AgxkmdStartGatesLoad(PAGXKMD_DEVICE_CONTEXT Dev);
/* TRUE when the stage gate permits `Stage`; records the stop when it does
 * not, so a gated stop is never mistaken for a failure. */
BOOLEAN AgxkmdStageAllowed(PAGXKMD_DEVICE_CONTEXT Dev,
                           enum apple_agx_gpu_stage Stage);
/*
 * Record that a firmware-boot sub-step COMPLETED. Monotonic: a later start
 * that gets less far never lowers a step already published in this boot's
 * record, because the record's contract is "the furthest point reached".
 */
VOID AgxkmdFirmwareStepReached(PAGXKMD_DEVICE_CONTEXT Dev,
                               enum apple_agx_gpu_firmware_step Step);
/*
 * TRUE when AgxMaxFirmwareStep permits running `Step`. On FALSE the stop is
 * recorded (flag FIRMWARE_STEP_GATED plus firmware_gate_stopped_step) so a
 * deliberate sub-step stop is never mistaken for a firmware failure.
 *
 * THE CALLER OWNS QUIESCE. From APPLE_AGX_GPU_FW_STEP_ASC_STARTED onward a
 * gated stop must go through AgxkmdFirmwareBootFail(), never a bare return:
 * the ASC CPU is out of reset and only that path proves it stopped.
 */
BOOLEAN AgxkmdFirmwareStepAllowed(PAGXKMD_DEVICE_CONTEXT Dev,
                                  enum apple_agx_gpu_firmware_step Step);
EVT_WDF_TIMER AgxkmdEvtStartSettleTimer;

/* ---- power.c: PMGR wrapper ---- */
NTSTATUS AgxkmdPowerUp(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdPowerEnableAuto(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdPowerCommit(PAGXKMD_DEVICE_CONTEXT Dev);
NTSTATUS AgxkmdPowerDown(PAGXKMD_DEVICE_CONTEXT Dev);

/* ---- objtable.c: locked wrapper over ../portable/agxkmd_objtable.[ch] ---- */
/* These take/release Dev->ObjTableLock internally; ioctl_*.c handlers call
 * these, never the bare agxkmd_* portable functions directly, so the lock
 * discipline lives in exactly one place. */
int AgxkmdObjVmCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t KernelStart, uint64_t KernelEnd,
                       uint32_t *OutVmId);
int AgxkmdObjVmDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId);
int AgxkmdObjBoCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t Size, uint32_t Flags, uint32_t VmId,
                       uint32_t *OutHandle);
int AgxkmdObjBoClose(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle);
int AgxkmdObjBoLookup(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle, struct agxkmd_bo *Out);
int AgxkmdObjBoSetMapped(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Handle, BOOLEAN Mapped);
int AgxkmdObjBindingMap(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint32_t BoHandle,
                         uint64_t Offset, uint64_t Range, uint64_t Addr, uint32_t Flags);
int AgxkmdObjBindingUnmap(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint64_t Addr,
                           uint64_t Range);
int AgxkmdObjBindingDropBo(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t BoHandle);
int AgxkmdObjBindingValidateBatch(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                                  const struct ntasi_kmd_uapi_gem_bind_op *Ops,
                                  uint32_t Count);
int AgxkmdObjBindingCommitBatch(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                                const struct ntasi_kmd_uapi_gem_bind_op *Ops,
                                uint32_t Count);
int AgxkmdObjBindingSnapshotVm(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                               struct agxkmd_binding *Out, uint32_t Capacity,
                               uint32_t *OutCount);
int AgxkmdObjQueueCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint32_t Priority,
                          uint64_t UscExecBase, uint32_t *OutQueueId);
int AgxkmdObjQueueDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId);
int AgxkmdObjQueueLookup(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t QueueId, struct agxkmd_queue *Out);
int AgxkmdObjVmLookup(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, struct agxkmd_vm *Out);

#endif /* AGXKMD_H */
