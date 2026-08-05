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

/* One DIRQL ISR pass drains at most this many I2A messages into the replay
 * ring. It matches completion.c's AGXKMD_MAILBOX_SERVICE_LIMIT so a full
 * bounded service pass always fits without ever wrapping over unread
 * entries; the ISR reports "still non-empty at the bound" through
 * MailboxRingOverflow instead of overwriting. */
#define AGXKMD_MAILBOX_RING_CAPACITY 1024u

/* Exact current-Linux-Asahi context-0 protection classes. Keep this typed:
 * accepting a caller-supplied raw PTE would let a firmware allocation escape
 * the visibility/cacheability contract pinned in pgtable.rs. */
typedef enum _AGXKMD_UAT_KERNEL_PROTECTION {
    AgxkmdUatKernelFwPrivateRw = 0,
    AgxkmdUatKernelGpuRoFwPrivateRw,
    AgxkmdUatKernelFwSharedRw,
    AgxkmdUatKernelFwSharedRo,
    AgxkmdUatKernelGpuSharedRw,
    AgxkmdUatKernelProtectionCount
} AGXKMD_UAT_KERNEL_PROTECTION;

typedef struct _AGXKMD_KERNEL_MAPPING {
    BOOLEAN InUse;
    uint64_t DeviceAddress;
    SIZE_T PageCount;
    AGXKMD_UAT_KERNEL_PROTECTION Protection;
} AGXKMD_KERNEL_MAPPING, *PAGXKMD_KERNEL_MAPPING;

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

#define AGXKMD_VM_HEAP_LIFETIME_QUEUE_PERSISTENT 2u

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

    /*
     * Bring-up safety state. See cores/agx-start-guard-core.
     *
     * StartGuard is the persisted crash-once-then-refuse record; StageGate is
     * the AgxMaxInitStage bisection knob. Both are established at the very
     * top of EvtDevicePrepareHardware, BEFORE any mapping, any PMGR write,
     * and before the mailbox WDFINTERRUPT is created.
     */
    struct ntasi_agx_start_guard_record StartGuard;
    struct ntasi_agx_start_stage_gate StageGate;
    /*
     * The same gate primitive applied to enum apple_agx_gpu_firmware_step
     * instead of enum apple_agx_gpu_stage, so AgxkmdFirmwareBoot()'s interior
     * -- everything inside stage 12 -- can be bisected without a boot. Read
     * from AgxMaxFirmwareStep; absent means "no cap".
     */
    struct ntasi_agx_start_stage_gate FirmwareStepGate;
    BOOLEAN StartGuardArmed;
    /* Set only after KMDF has connected every interrupt and invoked
     * EvtDeviceD0EntryPostInterruptsEnabled.  A D0Entry failure unwind also
     * calls D0Exit/ReleaseHardware; those callbacks must not mistake that
     * unwind for proof that the dangerous start survived. */
    BOOLEAN StartReachedPostInterrupts;
    /*
     * Non-periodic settle timer. If the machine is still alive when it fires
     * the start is believed and StartGuard is disarmed. A bugcheck before
     * then leaves the record armed on disk, and the next start refuses.
     */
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
    volatile LONG CompletionPathPoisoned;
    /*
     * Raw I2A messages captured by the DIRQL ISR for passive replay.
     *
     * Producer: AgxkmdEvtInterruptIsr at DIRQL, under the interrupt's own
     * spin lock, which is the only writer of Tail.
     * Consumer: AgxkmdEvtInterruptWorkItem at PASSIVE_LEVEL, the only writer
     * of Head. KMDF runs at most one EvtInterruptWorkItem per interrupt at a
     * time, so the consumer needs no additional serialization.
     */
    struct ntasi_asc_message MailboxRing[AGXKMD_MAILBOX_RING_CAPACITY];
    volatile LONG MailboxRingHead;
    volatile LONG MailboxRingTail;
    /* The ISR hit its bound with the level FIFO still non-empty, i.e. a
     * wedged or hostile firmware peer. Poisons the completion path. */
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
} AGXKMD_DEVICE_CONTEXT, *PAGXKMD_DEVICE_CONTEXT;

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
/* Recovery-only cleanup. Caller holds QueueLock (and AsyncWorkerLock when
 * racing hardware completion) so retained PREPARED aliases cannot change. */
NTSTATUS AgxkmdSubmissionAbortPreparedLocked(
    PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Slot);
EVT_WDF_WORKITEM AgxkmdEvtSubmissionWorkItem;
EVT_WDF_REQUEST_CANCEL AgxkmdEvtAsyncSubmitCancel;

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
VOID AgxkmdPublishFirstFailureTelemetry(PAGXKMD_DEVICE_CONTEXT Dev);
VOID AgxkmdClearFirstFailureTelemetry(PAGXKMD_DEVICE_CONTEXT Dev);

/* ---- startguard.c: crash-once-then-refuse + AgxMaxInitStage ---- */
/*
 * Read AgxMaxInitStage / AgxForceStart and the persisted guard record, apply
 * a ForceStart override, and decide. Never fails: an unreadable registry
 * yields an absent gate and an unarmed guard, because a safety check that
 * cannot run must not be able to permanently refuse the device either.
 */
enum ntasi_agx_start_guard_verdict
AgxkmdStartGuardEvaluate(PAGXKMD_DEVICE_CONTEXT Dev);
/* Persist ARMED before the first irreversible step of a start. */
VOID AgxkmdStartGuardArm(PAGXKMD_DEVICE_CONTEXT Dev,
                         enum apple_agx_gpu_stage Stage);
/* Persist the refusal (keeps ARMED set) after AgxkmdStartGuardEvaluate
 * returned REFUSE. */
VOID AgxkmdStartGuardNoteRefusal(PAGXKMD_DEVICE_CONTEXT Dev);
/* Persist the disarm once the start is believed. Idempotent. */
VOID AgxkmdStartGuardDisarm(PAGXKMD_DEVICE_CONTEXT Dev);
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
