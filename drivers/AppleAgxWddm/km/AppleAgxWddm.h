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
 * AppleAgxWddm is the sole live AGX owner in the production NTAS0024 topology.
 * AppleDisplay owns the separate DCP scanout engine; AppleAgxGpu contributes
 * the portable cores compiled into this binary but does not bind concurrently.
 * Entry points fail closed rather than succeeding silently -- a miniport that
 * lies to dxgkrnl corrupts the desktop.
 */

/*
 * Pin the functional DDI revision before any WDK header is included.
 *
 * d3dukmdt.h deliberately defaults an undefined DXGKDDI_INTERFACE_VERSION to
 * the newest revision in that WDK.  The pinned 26100 WDK therefore made this
 * driver register a WDDM 3.2 DRIVER_INITIALIZATION_DATA even though its real
 * callback surface is WDDM 2.0.  dxgkrnl quite correctly rejected the later
 * WDDM 2.0 capability claim as STATUS_REVISION_MISMATCH.
 *
 * 0x5023 is DXGKDDI_INTERFACE_VERSION_WDDM2_0 in every WDK that exposes the
 * WDDM 2.0 interface.  It has to be numeric here because the symbolic name is
 * declared by the header whose conditional layout this definition controls.
 */
#define AGXW_DDI_INTERFACE_VERSION 0x5023
#if defined(DXGKDDI_INTERFACE_VERSION)
#if DXGKDDI_INTERFACE_VERSION != AGXW_DDI_INTERFACE_VERSION
#error AppleAgxWddm must be compiled with the WDDM 2.0 DDI interface
#endif
#else
#define DXGKDDI_INTERFACE_VERSION AGXW_DDI_INTERFACE_VERSION
#endif

#include <ntddk.h>
#include <dispmprt.h>

_Static_assert(DXGKDDI_INTERFACE_VERSION ==
                   DXGKDDI_INTERFACE_VERSION_WDDM2_0,
               "AppleAgxWddm DDI table must be WDDM 2.0");

#include "agxw_contract.h"
#include "agxw_completion.h"
#include "agxw_context.h"
#include "agxw_context0.h"
#include "agxw_firmware.h"
#include "agxw_hardware.h"
#include "agxw_kernel_uat.h"
#include "agxw_kernel_policy.h"
#include "agxw_memory.h"
#include "agxw_paging.h"
#include "agxw_queue.h"
#include "agxw_resources.h"
#include "agxw_startmode.h"
#include "agxw_uat_backend.h"
#include "agxw_vm.h"
#include "apple_pmgr.h"
#include "AppleAscCore.h"
#include "agx_rtkit_transport.h"
#include "agx_initdata.h"
#include "agx_hwdata_iomap.h"
#include "agx_cmdstream.h"
#include "agx_queue.h"
#include "agx_publication_coordinator.h"
#include "agx_submission_ring_publish.h"
#include "agx_heap_set.h"
#include "agx_time.h"
#include "agx_bo_backing.h"
#include "agxkmd_t6020_params.h"
#include "AppleDisplayLibrary.h"

#define AGXW_POOL_TAG 'WXGA' /* "AGXW" */

#define AGXW_CHIP_ID_T6020 0x6020u
#define AGXW_MAILBOX_DRAIN_LIMIT 1024u
#define AGXW_MAILBOX_RING_CAPACITY 8193u
#define AGXW_APPLICATION_RING_CAPACITY 1025u
#define AGXW_LEGACY_NOTIFICATION_CAPACITY 256u

typedef struct _AGXW_QUEUE_BACKEND_STATE AGXW_QUEUE_BACKEND_STATE,
    *PAGXW_QUEUE_BACKEND_STATE;
typedef struct _AGXW_SUBMIT_BACKING AGXW_SUBMIT_BACKING,
    *PAGXW_SUBMIT_BACKING;
typedef struct _AGXW_ALLOCATION AGXW_ALLOCATION, *PAGXW_ALLOCATION;
struct ntasi_agx_submission_memory_plan;
struct ntasi_agx_submission_binding_set;
struct ntasi_agx_submit_plan;
struct ntasi_agx_publication_owner_live;
struct agxw_submit_transaction;
struct agxw_completion_store;
struct agxw_completion_transaction;
struct agxw_completion_notification;
struct ntasi_agx_event_channel_live;
struct ntasi_agx_event_drain_buffer;

typedef struct _AGXW_KERNEL_ALLOCATION {
    PMDL Mdl;
    PVOID CpuAddress;
    uint64_t *PhysicalPages;
    SIZE_T PageCount;
    SIZE_T Size;
    MEMORY_CACHING_TYPE CacheType;
} AGXW_KERNEL_ALLOCATION, *PAGXW_KERNEL_ALLOCATION;

typedef struct _AGXW_INITDATA_ALLOCATION {
    AGXW_KERNEL_ALLOCATION Backing;
    uint64_t PrimaryDva;
    uint64_t SecondaryDva;
    BOOLEAN PrimaryMapped;
    BOOLEAN SecondaryMapped;
} AGXW_INITDATA_ALLOCATION, *PAGXW_INITDATA_ALLOCATION;

typedef struct _AGXW_MMIO_MAPPING {
    BOOLEAN InUse;
    uint64_t Dva;
    SIZE_T PageCount;
} AGXW_MMIO_MAPPING, *PAGXW_MMIO_MAPPING;

#define AGXW_FIRMWARE_BOOT_TRACE_VALUE_NAME L"AgxwFirmwareBootTrace"
#define AGXW_FIRMWARE_BOOT_TRACE_MAGIC 0x54465741u /* 'AWFT', LE */
#define AGXW_FIRMWARE_BOOT_TRACE_VERSION 1u

#define AGXW_ASC_BOOT_TRACE_VALUE_NAME L"AgxwAscBootTrace"
#define AGXW_ASC_BOOT_TRACE_MAGIC 0x54534141u /* 'AAST', LE */
#define AGXW_ASC_BOOT_TRACE_VERSION 1u
#define AGXW_PAGING_DIAGNOSTICS_VALUE_NAME L"AgxwPagingDiagnostics"
#define AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE (1u << 0)
#define AGXW_ASC_BOOT_TRACE_FLAG_POST_RELEASE (1u << 1)
#define AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL (1u << 2)
#define AGXW_ASC_BOOT_TRACE_FLAG_MASK                                      \
    (AGXW_ASC_BOOT_TRACE_FLAG_PRE_RELEASE |                               \
     AGXW_ASC_BOOT_TRACE_FLAG_POST_RELEASE |                              \
     AGXW_ASC_BOOT_TRACE_FLAG_BOOT_TERMINAL)

/* Volatile boot evidence is copied before firmware rollback can reset RTKit,
 * then written at PASSIVE_LEVEL after the outer hardware transaction returns.
 * This deliberately remains separate from the stable 48-byte FULL result. */
struct agxw_firmware_boot_trace {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t valid;
    int32_t rtkit_result;
    int32_t platform_status;
    int32_t release_status;
    uint32_t firmware_flags;
    uint32_t boot_step;
    uint32_t poll_attempts;
    uint32_t epmap_rounds;
    uint32_t messages_received;
    uint32_t messages_sent;
    uint32_t hello_version;
    uint32_t last_rx_endpoint;
    uint32_t last_tx_endpoint;
    uint64_t last_rx_payload;
    uint64_t last_tx_payload;
    int32_t last_sync_status;
    uint32_t sync_calls;
    uint32_t sync_failures;
    uint32_t direct_fallback_messages;
    uint32_t raw_i2a_control;
    uint32_t runtime_booted;
    uint32_t runtime_crashed;
    uint32_t reserved;
};

_Static_assert(sizeof(struct agxw_firmware_boot_trace) == 112u,
               "firmware boot trace ABI drift");

/*
 * ASC release-boundary evidence is intentionally a separate registry ABI.
 * AWFT v1 is already deployed and its exact 112-byte decoder must remain
 * useful for older packages. AAST v1 records only observations; none of its
 * values are consulted by the start or recovery path.
 *
 * Mailbox control words carry ENABLE bit 0, WPTR [11:8], RPTR [15:12],
 * FULL/EMPTY/OVERFLOW bits [16:18], and FIFOCNT [23:20]. Keeping the raw A2I
 * and I2A words makes pointer/fifo diagnosis possible without baking those
 * fields into this ABI. The pre/post samples bracket the proven Asahi-shaped
 * SGX-poke + CPU_CONTROL.START release sequence. The terminal sample is
 * frozen immediately when the bounded RTKit boot returns, before rollback.
 */
struct agxw_asc_boot_trace {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t valid;
    uint32_t sample_flags;
    uint32_t reserved_header;

    uint32_t cpu_control_before;
    uint32_t cpu_status_before;
    uint32_t a2i_control_before;
    uint32_t i2a_control_before;

    uint32_t cpu_control_after;
    uint32_t cpu_status_after;
    uint32_t a2i_control_after;
    uint32_t i2a_control_after;

    uint32_t cpu_control_terminal;
    uint32_t cpu_status_terminal;
    uint32_t a2i_control_terminal;
    uint32_t i2a_control_terminal;

    uint32_t pmgr_gpx_before;
    uint32_t pmgr_afr_before;
    uint32_t pmgr_gfx_before;
    uint32_t pmgr_gpx_terminal;
    uint32_t pmgr_afr_terminal;
    uint32_t pmgr_gfx_terminal;

    uint32_t sgx_poke_before;
    uint32_t sgx_poke_after;
    uint32_t sgx_poke_terminal;
    uint32_t reserved_tail;
};

_Static_assert(sizeof(struct agxw_asc_boot_trace) == 112u,
               "ASC boot trace ABI drift");

/* The SDK's UNREFERENCED_PARAMETER expands to a bare `(P)`, which trips
 * -Wunused-value under clang-cl at /W4 /WX when it appears inside a macro
 * expansion. `(void)(P)` is the form clang accepts everywhere. */
#define AGXW_UNUSED(P) ((void)(P))

/* VidMm's aperture offsets are not AGX bus addresses. Each live range is
 * backed by an MDL whose PFN array is the sole provenance for translating the
 * segment offset into a system physical address. The array is allocated once
 * at AddDevice, so BuildPagingBuffer never allocates from the paging path. */
#define AGXW_APERTURE_MAPPING_CAPACITY 4096u
#define AGXW_PAGE_TABLE_SHADOW_CAPACITY 4096u

typedef struct _AGXW_APERTURE_MAPPING {
    SIZE_T OffsetInPages;
    SIZE_T NumberOfPages;
    PMDL Mdl;
    ULONG MdlOffset;
    PHYSICAL_ADDRESS DummyPage;
    PVOID CpuAddress;
    HANDLE Device;
    HANDLE Allocation;
    UINT MapFlags;
    BOOLEAN InUse;
    BOOLEAN Dummy;
} AGXW_APERTURE_MAPPING, *PAGXW_APERTURE_MAPPING;

/*
 * VidMm backs an aperture allocation with arbitrary 4 KiB PFNs. AGX table
 * descriptors, however, name one physically contiguous/aligned 16 KiB page.
 * Each live implicit page-table allocation therefore has a driver-owned
 * hardware twin. The VidMm bytes remain canonical and are mirrored on every
 * UPDATE_PAGE_TABLE so eviction/remap can reconstruct a new twin exactly.
 *
 * VidMm can publish the canonical first PFN before either the CPU alias or the
 * corresponding MAP_APERTURE_SEGMENT. CanonicalPhysicalAddress is therefore
 * the earliest identity; VidMmCpuAddress and then BackingMdl + offset are bound
 * as those callbacks arrive. HardwareCpuAddress owns one
 * MmAllocateContiguousMemory allocation; no copied/split aperture-ledger entry
 * ever owns that allocation.
 */
typedef struct _AGXW_PAGE_TABLE_SHADOW {
    PMDL BackingMdl;
    ULONG BackingMdlOffset;
    PVOID VidMmCpuAddress;
    PVOID HardwareCpuAddress;
    PHYSICAL_ADDRESS HardwarePhysicalAddress;
    uint64_t CanonicalPhysicalAddress;
    HANDLE OwnerProcess;
    BOOLEAN InUse;
} AGXW_PAGE_TABLE_SHADOW, *PAGXW_PAGE_TABLE_SHADOW;

/* Per-DMA-buffer paging-packet tracking (DeviceLock).
 *
 * dxgmms2 runs two kinds of CPU-virtual paging buffer against this driver,
 * MEASURED on hardware in 0.1.161/0.1.162:
 *
 *  - the adapter-global paging queue presents byte-free/aligned packets whose
 *    operations VidMm completes immediately on the CPU when no DMA bytes are
 *    consumed (this immediate path is what CreateSynchronizationObject's
 *    fence-storage residency and the memory probe depend on); and
 *  - the dedicated UpdateGpuVirtualAddress paging companion reuses ONE
 *    persistent buffer whose packet-start cursor never re-aligns (it is
 *    presented at base+8 for every packet after the first), and whose
 *    monitored-fence signal is attached to the SUBMITTED scheduler packet --
 *    a byte-free packet there is never submitted and strands the fence.
 *
 * Each tracked buffer is identified by its stable end pointer
 * (pDmaBuffer + DmaSize).  Only buffers that have emitted a token are
 * tracked; on them the recorded packet-start rewind point and the expected
 * in-packet continuation cursor distinguish "first operation of a new packet"
 * (token required) from "further operation of the current packet" (byte-free,
 * preserving VidMm's immediate completion). */
#define AGXW_PAGING_BUFFER_TRACK_CAPACITY 32u

/* Live SystemContext registry capacity.  One adapter-global paging context
 * plus one UpdateGpuVirtualAddress companion per rendering device; 64 covers
 * many concurrent GPU clients with margin. */
#define AGXW_PAGING_CTX_REG_CAP 64u

typedef struct _AGXW_PAGING_BUFFER_TRACK {
    ULONG_PTR BufferEnd;    /* pDmaBuffer + DmaSize: stable buffer identity */
    ULONG_PTR Continuation; /* expected cursor of the next in-packet op */
    ULONG_PTR PacketStart;  /* observed persistent packet-start rewind point */
    ULONG LastSeen;         /* rolling clock for least-recently-seen reuse */
    BOOLEAN InUse;
} AGXW_PAGING_BUFFER_TRACK, *PAGXW_PAGING_BUFFER_TRACK;

typedef struct _AGXW_DISPLAY_ALLOCATION_VIEW {
    HANDLE Allocation;
    uint64_t Size;
    UINT Width;
    UINT Height;
    D3DDDIFORMAT Format;
} AGXW_DISPLAY_ALLOCATION_VIEW, *PAGXW_DISPLAY_ALLOCATION_VIEW;

#define AGXW_DISPLAY_ALLOCATION_TRACE_MAGIC 0x54414441u /* 'ADAT', LE */
#define AGXW_DISPLAY_ALLOCATION_TRACE_VERSION 1u
#define AGXW_DISPLAY_ALLOCATION_TRACE_VALUE_NAME \
    L"AgxwDisplayAllocationTrace"

/* Cumulative display-topology allocation evidence. AgxwAdmissionTrace keeps
 * the last global admission callback and can be overwritten by DWM context
 * creation; this record retains every relevant call family independently. */
struct agxw_display_allocation_trace {
    UINT32 Magic;
    UINT32 Version;
    UINT32 StructSize;

    volatile LONG StandardCalls;
    volatile LONG StandardStatus;
    volatile LONG StandardType;
    volatile LONG StandardPointerMask;
    volatile LONG StandardSuppliedSizes;
    volatile LONG StandardReturnedSizes;

    volatile LONG CreateCalls;
    volatile LONG CreateStatus;
    volatile LONG CreateFlags;
    volatile LONG CreateCount;
    volatile LONG CreatePrivateSizes;
    volatile LONG CreateOutputSize;

    volatile LONG OpenCalls;
    volatile LONG OpenStatus;
    volatile LONG OpenFlags;
    volatile LONG OpenCount;
    volatile LONG OpenSubresource;
    volatile LONG OpenRuntimeHandle;

    volatile LONG DescribeCalls;
    volatile LONG DescribeStatus;
    volatile LONG DescribeWidth;
    volatile LONG DescribeHeight;
    volatile LONG DescribeFormat;
};

_Static_assert(sizeof(struct agxw_display_allocation_trace) == 104u,
               "display-allocation telemetry ABI drift");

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
    struct agxw_display_allocation_trace DisplayAllocationTrace;
    BOOLEAN Started;
    BOOLEAN Stopping;
    /* PnP StopDevice cannot require dxgkrnl to destroy its system devices,
     * VMs and contexts before the stop callback returns.  A retained stop
     * proves ASC DMA is off while leaving those logical objects reachable;
     * the next StartDevice finishes the old hardware transaction only after
     * dxgkrnl has released the device/VM layer, then performs a fresh boot. */
    BOOLEAN PnpRetainedStop;
    BOOLEAN HardwarePrepared;
    BOOLEAN FirmwareBooted;
    /* The panel/DCP/VidPN implementation is the same AppleDisplay state
     * machine used by the former standalone KMDOD, embedded here so dxgkrnl
     * sees one full display+render adapter rather than two competing FDOs. */
    APPLE_DISPLAY_DEVICE Display;
    BOOLEAN DisplayInitialized;
    BOOLEAN DisplayStarted;
    volatile LONG DisplayFlipPublishLock;
    WORK_QUEUE_ITEM DisplayFlipWorkItem;
    AGXW_DISPLAY_ALLOCATION_VIEW DisplayFlipPendingView;
    PHYSICAL_ADDRESS DisplayFlipPendingAddress;
    /* A full WDDM adapter must publish a steady CRTC cadence even when no
     * new flip is armed.  The timer DPC enters dxgkrnl's interrupt
     * synchronization boundary before reporting the address that was
     * actually copied into the inherited framebuffer. */
    KTIMER DisplayVsyncTimer;
    KDPC DisplayVsyncTimerDpc;
    EX_RUNDOWN_REF DisplayVsyncRundown;
    volatile LONG DisplayVsyncRundownCompleted;
    volatile LONG DisplayVsyncEnabled;
    volatile LONG64 DisplayFlipDisplayedAddress;
    volatile LONG DisplayFlipWorkQueued;
    volatile LONG DisplayFlipPoisoned;
    volatile LONG DisplayFlipGeneration;
    volatile LONG DisplayFlipCompletedGeneration;
    volatile LONG DisplayFlipLastStatus;
    /* Set only after the TDR fail-stop independently reads CPU_CONTROL.START
     * clear. AppleAscCore deliberately treats CPU_STATUS as diagnostic-only;
     * later no-ACK teardown must use this control-register proof instead of
     * inferring quiescence from lifecycle bits. */
    volatile LONG TdrDmaQuiesced;
    struct agxw_hardware_state HardwareState;
    struct agxw_hardware_ops HardwareOps;

    /* Translated `_CRS` and owned aperture mappings. The first four
     * HardwareOps stages populate these in order and clear them in reverse. */
    DXGK_DEVICE_INFO DeviceInfo;
    struct agxw_resource_inventory ResourceInventory;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR InterruptResource;
    PVOID ApertureBases[NTASI_AGX_RESOURCE_COUNT];
    SIZE_T ApertureLengths[NTASI_AGX_RESOURCE_COUNT];
    BOOLEAN ResourceContractValid;
    BOOLEAN CarveoutsValidated;
    BOOLEAN AperturesMapped;
    BOOLEAN InterruptResourceValid;
    BOOLEAN HandoffValidated;

    /* --- identity, published through KMTQAITYPE_UMDRIVERPRIVATE --- */
    struct agxw_adapter_identity Identity;
    /* The complete GET_PARAMS record is measured from the powered SGX ID
     * registers.  It is immutable after StartDevice publishes Started. */
    struct ntasi_kmd_uapi_params_global MeasuredParams;
    BOOLEAN MeasuredParamsValid;

    /*
     * --- seams into drivers/AppleAgxGpu ---
     *
     * These are phase-owned aliases to the existing portable cores' live state.
     * The typed storage follows below; aliases remain NULL until their acquire
     * transaction publishes the corresponding state and return to NULL only
     * after its release transaction proves quiescence.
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
     * The void* aliases are not alternate implementations. They are uniform
     * lifecycle sentinels used by the nine-stage HardwareOps transaction while
     * the real, typed core state is embedded below.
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

    /* apple-pmgr-core owns the reversible GPX/AFR/GFX transaction. The trace
     * is retained across failure because a collapsed NTSTATUS cannot identify
     * which live PMGR predicate failed. */
    struct apple_pmgr_gpu_power GpuPower;
    struct apple_pmgr_gpu_trace GpuPowerTrace;
    BOOLEAN PowerDomainsAcquired;

    /* ASC ownership is separate from RTKit transport ownership. Context-0
     * waits for firmware's UAT magic, so the coprocessor must execute first;
     * teardown clears slot zero before it is stopped. */
    struct ntasi_asc_transport AscTransport;
    BOOLEAN AscCpuStarted;
    ULONG SgxPokeOriginal;
    BOOLEAN SgxPokeWritten;

    /* --- UAT firmware-shared mappings and user roots ---
     * The aperture stage supplies Ttbat/Handoff and their mapped extents. The
     * context-0 stage supplies KernelTtbr1Physical and configures UserUat.
     * VmBackend is already wired to this object, but returns DEVICE_NOT_READY
     * until those hardware-owned facts exist. */
    volatile struct ntasi_agx_uat_slot_ttbs *UatTtbat;
    SIZE_T UatTtbatLength;
    volatile struct ntasi_agx_uat_handoff *UatHandoff;
    SIZE_T UatHandoffLength;
    uint64_t KernelTtbr1Physical;
    struct agxw_context0_ops Context0Ops;
    struct agxw_context0_state Context0State;
    struct agxw_kernel_uat_ops KernelUatOps;
    struct agxw_kernel_uat_mapper KernelUatMapper;
    struct agxw_uat_backend UserUat;

    /* RTKit is initialized only after ASC and context-0 are live. Firmware
     * boot remains a later HardwareOps stage; initialization alone sends no
     * mailbox message and allocates no system buffer. */
    struct ntasi_agx_rtkit_transport RtkitTransportState;
    struct ntasi_agx_rtkit_dva_allocator RtkitDvaAllocator;
    BOOLEAN RtkitInitialized;

    /* Final firmware-stage ownership. Initdata and MMIO records are retained
     * on any failed quiesce/unmap so a later StopDevice can retry safely. */
    struct agxw_firmware_ops FirmwareOps;
    struct agxw_firmware_state FirmwareState;
    struct agxw_firmware_boot_trace FirmwareBootTrace;
    struct agxw_asc_boot_trace AscBootTrace;
    struct ntasi_agx_initdata_g14x_v13_5_plan InitdataPlan;
    struct ntasi_agx_initdata_g14x_v13_5_addresses InitdataAddresses;
    AGXW_INITDATA_ALLOCATION
        InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_COUNT];
    uint32_t InitdataAllocationCount;
    /* The firmware stage validates and freezes the source-generated DevCtrl
     * channel entry once. Queue teardown reuses this compact view instead of
     * placing the complete ~1 KiB channel-layout graph on dxgkrnl's already
     * deep DestroyContext stack. */
    struct ntasi_agx_initdata_channel_layout_entry DeviceControlChannel;
    BOOLEAN DeviceControlChannelReady;
    AGXW_MMIO_MAPPING MmioMappings[NTASI_AGX_IOMAP_MAX_ENTRIES + 1u];
    uint32_t MmioMappingCount;
    struct ntasi_agx_heap_set *HeapSetState;
    BOOLEAN InitdataGraphReady;
    BOOLEAN InitdataPublished;

    /* DIRQL acknowledges the level-triggered ASC line by copying raw FIFO
     * messages into MailboxRing. A preallocated system worker replays them
     * through RTKit at PASSIVE_LEVEL. Application messages are retained in a
     * second ring for the later Event/fence consumer and never discarded. */
    struct ntasi_asc_message *MailboxRing;
    struct ntasi_asc_message *ApplicationRing;
    volatile LONG MailboxRingHead;
    volatile LONG MailboxRingTail;
    volatile LONG ApplicationRingHead;
    volatile LONG ApplicationRingTail;
    volatile LONG MailboxOverflow;
    volatile LONG MailboxWorkQueued;
    volatile LONG MailboxQuiescing;
    volatile LONG MailboxPoisoned;
    /* Synchronous RTKit boot runs inside DxgkDdiStartDevice, before dxgkrnl
     * necessarily has a usable interrupt synchronization object. A failed
     * DxgkCbSynchronizeExecution may fall back to one direct raw FIFO read
     * only while this flag is set; normal runtime polling remains strictly
     * serialized against the ISR. */
    volatile LONG MailboxBootPolling;
    WORK_QUEUE_ITEM MailboxWorkItem;
    struct ntasi_asc_message MailboxReplayMessage;
    BOOLEAN MailboxReplayActive;
    BOOLEAN MailboxReplayConsumed;

    /* --- memory manager state --- */
    SIZE_T ApertureSegmentSize;

    /* One Dxgk device is one UAT context/ASID. The push lock serializes the
     * portable transaction and its PASSIVE_LEVEL page-table backend without
     * using a WDF object in this display miniport. VmBackend owns real NT root
     * allocation and TTBAT/TLBI callbacks but stays hardware-gated until the
     * context-0 startup stage configures its inherited TTBR1. */
    EX_PUSH_LOCK DeviceLock;
    struct agxw_vm_table VmTable;
    struct agxw_vm_backend VmBackend;
    struct _AGXW_DEVICE *UserDevices[AGXW_VM_CONTEXT_COUNT];
    /* Process objects are linked under DeviceLock. Opaque WDDM process
     * handles are matched in this list before their contents are touched. */
    struct _AGXW_PROCESS *ProcessList;
    /* VidMm can back a logical 16-KiB AGX leaf with four unrelated Windows
     * PFNs. Each live allocation therefore owns a native-page shadow and is
     * linked here for the conservative pre-submit / pre-notify coherency
     * barriers. The allocation objects remain private to Memory.c. */
    PAGXW_ALLOCATION AllocationList;
    ULONG AllocationCount;
    volatile LONG AllocationShadowBoundPages;
    volatile LONG AllocationShadowDirtyPages;
    volatile LONG64 AllocationShadowCopyInBytes;
    volatile LONG64 AllocationShadowCopyOutBytes;
    volatile LONG AllocationShadowSyncFailures;
    volatile LONG AllocationShadowFullSyncPages;
    volatile LONG AllocationShadowSubmissionTimeouts;
    /* Ownership-proof guard: a completion copy-out was refused because the
     * source pages are no longer backed by a live, non-Dummy aperture mapping
     * for the allocation (VidMm reclaimed them).  A nonzero count is direct
     * evidence the driver would otherwise have written 16 KiB through a stale
     * alias into recycled physical pages (the 0x133 write-after-free). */
    volatile LONG AllocationShadowStaleCopyOuts;
    volatile LONG AllocationShadowStaleLastPaLow;
    volatile LONG AllocationShadowStaleLastPaHigh;
    volatile LONG AllocationDestroyDeferrals;
    /* Zero-copy UMA census: valid allocation leaves encoded directly from the
     * source PA.  ZcLeaf4KValidCount is expected to stay 0 (everything is 64K
     * under the MinimumPageSize=64K contract); nonzero proves an allocation
     * slipped through 4K-granular and needs the group-coalesce contiguity. */
    volatile LONG ZcLeaf64KValidCount;
    volatile LONG ZcLeaf4KValidCount;
    UCHAR AllocationShadowStaging[NTASI_AGX_BO_UAT_PAGE_SIZE];
    KEVENT AllocationShadowSubmissionEvent;
    volatile LONG AllocationShadowSubmissionOwned;

    /* One WDDM context is one persistent AGX command queue. QueueInfo,
     * GpuContextData, all three rings and device-global Event arrays are
     * UAT-backed here. Buffer/TVB and command publication remain properties
     * of the later SubmitCommandVirtual transaction. */
    struct agxw_context_table ContextTable;
    struct agxw_context_backend ContextBackend;
    DXGK_CONTEXTINFO ContextInfoTemplate;
    BOOLEAN ContextBackendInstalled;
    /* Allocated at AddDevice so a successful firmware start cannot later be
     * invalidated by nonpaged queue-ledger allocation failure. Heap blocks
     * themselves are provisioned lazily and retained through firmware ACK. */
    PAGXW_QUEUE_BACKEND_STATE QueueBackendState;
    /* BuildPagingBuffer is serialized by DeviceLock. Keeping the largest
     * possible translated table in the adapter removes a nonpaged-pool
     * allocation (and therefore an unrecoverable low-memory failure) from
     * VidMm's paging path. */
    uint64_t PagingStaging[AGXW_PAGING_MAX_STAGED_ENTRIES];
    PAGXW_APERTURE_MAPPING ApertureMappings;
    ULONG ApertureMappingCapacity;
    ULONG ApertureMappingCount;
    PAGXW_PAGE_TABLE_SHADOW PageTableShadows;
    ULONG PageTableShadowCapacity;
    ULONG PageTableShadowCount;
    /* Token-emitting paging-buffer identities (DeviceLock).  Bounds the
     * per-packet scheduler token to the buffers that need it -- see
     * AGXW_PAGING_BUFFER_TRACK. */
    AGXW_PAGING_BUFFER_TRACK PagingBufferTracks[
        AGXW_PAGING_BUFFER_TRACK_CAPACITY];
    ULONG PagingBufferTrackClock;
    volatile LONG PagingPoisoned;
    /* BuildPagingBuffer may publicly return only SUCCESS, ALLOCATION_BUSY or
     * INSUFFICIENT_DMA_BUFFER. Preserve the first/latest internal refusal for
     * debugger inspection while the public boundary fails closed with BUSY. */
    volatile LONG PagingFailureCount;
    volatile LONG PagingFailureStatus;
    volatile LONG PagingFailureOperation;
    volatile LONG PagingFailureDetail;
    volatile LONG PagingUpdateFlags;
    volatile LONG PagingUpdateLevel;
    volatile LONG PagingUpdateStartIndex;
    volatile LONG PagingUpdateEntryCount;
    volatile LONG PagingUpdateAllocationPresent;
    volatile LONG PagingUpdateMode;
    volatile LONG PagingUpdatePtePageSize;
    volatile LONG PagingUpdatePteValid;
    volatile LONG PagingUpdatePteSegment;
    volatile LONG PagingUpdateFirstVaLow;
    volatile LONG PagingUpdateFirstVaHigh;
    volatile LONG PagingUpdateAllocationOffsetLow;
    volatile LONG PagingUpdateAllocationOffsetHigh;
    volatile LONG PagingUpdatePteAddressLow;
    volatile LONG PagingUpdatePteAddressHigh;
    volatile LONG QueueCreateFailureStep;
    volatile LONG QueueCreateFailureStatus;
    volatile LONG QueueDestroyEntryCount;
    volatile LONG QueueDestroySuccessCount;
    volatile LONG QueueDestroyFailureCount;
    volatile LONG QueueDestroyLastContextId;
    volatile LONG QueueDestroyLastStage;
    volatile LONG QueueDestroyLastStatus;
    volatile LONG RootPublishFailureReason;
    volatile LONG RootPublishDeviceReferences;
    volatile LONG RootPublishMatchingVmCount;
    volatile LONG RootPublishOldRootLow;
    volatile LONG RootPublishOldRootHigh;
    volatile LONG RootPublishNewRootLow;
    volatile LONG RootPublishNewRootHigh;
    /* Sticky lifecycle evidence for process-exit leaks.  Successful user
     * submission is not a teardown proof: dxgkrnl can discard a failed
     * DestroyContext/Device return and leave an ASID plus its VidMm table
     * twins resident.  These counters make the exact first broken boundary
     * observable through the existing read-only paging diagnostics. */
    volatile LONG ContextDestroyEntryCount;
    volatile LONG ContextDestroySuccessCount;
    volatile LONG ContextDestroyFailureCount;
    volatile LONG ContextDestroyLastStatus;
    volatile LONG ContextDestroyLastBackendStatus;
    volatile LONG ContextDestroyLastResult;
    volatile LONG DeviceDestroyEntryCount;
    volatile LONG DeviceDestroySuccessCount;
    volatile LONG DeviceDestroyFailureCount;
    volatile LONG DeviceDestroyLastStatus;
    volatile LONG DeviceDestroyLastDetail;
    volatile LONG DeviceDestroyLastVmResult;
    volatile LONG DeviceDestroyLastBackendStatus;
    volatile LONG ProcessDestroyEntryCount;
    volatile LONG ProcessDestroySuccessCount;
    volatile LONG ProcessDestroyFailureCount;
    volatile LONG ProcessDestroyLastStatus;
    volatile LONG ProcessDestroyLastDetail;
    volatile LONG SubmitDiagGeneration;
    volatile LONG SubmitDiagPhase;
    volatile LONG SubmitDiagVmId;
    volatile LONG SubmitDiagQueueId;
    volatile LONG SubmitDiagHardwareCommandCount;
    volatile LONG SubmitDiagNotificationCount;
    volatile LONG SubmitDiagCommandCount[3];
    volatile LONG SubmitDiagEventCount[3];
    volatile LONG SubmitDiagPipeMask;
    volatile LONG SubmitDiagCdmBaseLow;
    volatile LONG SubmitDiagCdmBaseHigh;
    volatile LONG SubmitDiagCdmEndLow;
    volatile LONG SubmitDiagCdmEndHigh;
    volatile LONG SubmitDiagCdmWalkStatus;
    volatile LONG SubmitDiagCdmPhysicalLow;
    volatile LONG SubmitDiagCdmPhysicalHigh;
    volatile LONG SubmitDiagCdmWord[4];
    volatile LONG SubmitDiagUscBaseLow;
    volatile LONG SubmitDiagUscBaseHigh;
    volatile LONG SubmitDiagUscWalkStatus;
    volatile LONG SubmitDiagUscPhysicalLow;
    volatile LONG SubmitDiagUscPhysicalHigh;
    volatile LONG SubmitDiagWorkDvaLow;
    volatile LONG SubmitDiagWorkDvaHigh;
    volatile LONG SubmitDiagComputeRingCount;
    volatile LONG SubmitDiagTargetStamp;
    volatile LONG SubmitDiagDdiEntryCount;
    volatile LONG SubmitDiagDdiStage;
    volatile LONG SubmitDiagDdiStatus;
    volatile LONG SubmitDiagDdiFlags;
    volatile LONG SubmitDiagDdiNode;
    volatile LONG SubmitDiagDdiEngine;
    volatile LONG SubmitDiagDdiDmaSize;
    volatile LONG SubmitDiagDdiUmdPrivateSize;
    volatile LONG SubmitDiagDdiPrivateSize;
    volatile LONG SubmitDiagDdiVaLow;
    volatile LONG SubmitDiagDdiVaHigh;
    volatile LONG SubmitDiagDdiContextLow;
    volatile LONG SubmitDiagDdiContextHigh;
    volatile LONG LegacySubmitDiagEntryCount;
    volatile LONG LegacySubmitDiagFlags;
    volatile LONG LegacySubmitDiagNode;
    volatile LONG LegacySubmitDiagEngine;
    volatile LONG LegacySubmitDiagSegment;
    volatile LONG LegacySubmitDiagDmaSize;
    volatile LONG LegacySubmitDiagStart;
    volatile LONG LegacySubmitDiagEnd;
    volatile LONG LegacySubmitDiagPrivateSize;
    volatile LONG LegacySubmitDiagPrivateStart;
    volatile LONG LegacySubmitDiagPrivateEnd;
    volatile LONG LegacySubmitDiagVaLow;
    volatile LONG LegacySubmitDiagVaHigh;
    volatile LONG LegacySubmitDiagPhysicalLow;
    volatile LONG LegacySubmitDiagPhysicalHigh;
    volatile LONG LegacySubmitDiagContextLow;
    volatile LONG LegacySubmitDiagContextHigh;
    volatile LONG LegacySubmitDiagFence;
    volatile LONG SubmitDiagDmaVmId;
    volatile LONG SubmitDiagDmaFetchStatus;
    volatile LONG SubmitDiagDmaWalkStatus;
    volatile LONG SubmitDiagDmaPathStatus;
    volatile LONG SubmitDiagDmaFailureVaLow;
    volatile LONG SubmitDiagDmaFailureVaHigh;
    volatile LONG SubmitDiagDmaTtbr0Low;
    volatile LONG SubmitDiagDmaTtbr0High;
    volatile LONG SubmitDiagDmaTtbr1Low;
    volatile LONG SubmitDiagDmaTtbr1High;
    volatile LONG SubmitDiagDmaPathCount;
    volatile LONG SubmitDiagDmaPathPaLow[3];
    volatile LONG SubmitDiagDmaPathPaHigh[3];
    volatile LONG SubmitDiagDmaPathValueLow[3];
    volatile LONG SubmitDiagDmaPathValueHigh[3];
    volatile LONG SubmitTransportAttempts;
    volatile LONG SubmitTransportStatus;
    volatile LONG SubmitTransportCommitted;
    volatile LONG SubmitTransportIrreversible;
    volatile LONG SubmitTerminalFaulted;
    volatile LONG SubmitPublishStatus;
    volatile LONG CompletionNotifyCount;
    volatile LONG CompletionNotifySucceeded;
    volatile LONG CompletionNotifyFault;
    volatile LONG CompletionNotifyFence;
    volatile LONG CompletionNotifyInterruptType;
    volatile LONG CompletionNotifyPageFaultFlags;
    volatile LONG CompletionNotifyStatus;
    volatile LONG TdrDeferredAbandon;
    volatile LONG CompletionMessageEndpoint;
    volatile LONG CompletionMessagePayloadLow;
    volatile LONG CompletionMessagePayloadHigh;
    volatile LONG CompletionEventPrepareResult;
    volatile LONG CompletionEventKind;
    volatile LONG CompletionEventTimeoutCounter;
    volatile LONG CompletionEventTimeoutUnk;
    volatile LONG CompletionEventTimeoutSlot;
    volatile LONG CompletionEventBeforeRptr;
    volatile LONG CompletionEventBeforeWptr;
    volatile LONG CompletionEventActionCount;
    volatile LONG CompletionEventActionTokenLow;
    volatile LONG CompletionEventActionTokenHigh;
    volatile LONG CompletionProgressStatus;
    volatile LONG CompletionProgressQueueId;
    volatile LONG CompletionProgressQueueGeneration;
    volatile LONG CompletionProgressPriority;
    volatile LONG CompletionPipeChannelRptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionPipeChannelWptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionWorkQueueDoneptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionWorkQueueRptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG CompletionWorkQueueWptr[NTASI_AGX_QUEUE_PIPE_COUNT];
    volatile LONG SubmitComputeHelperBinary;
    volatile LONG SubmitComputeHelperCfg;
    volatile LONG SubmitComputeSamplerCount;
    volatile LONG SubmitComputeHelperDataLow;
    volatile LONG SubmitComputeHelperDataHigh;
    volatile LONG SubmitComputeSamplerHeapLow;
    volatile LONG SubmitComputeSamplerHeapHigh;
    volatile LONG SubmitComputeShaderDvaLow;
    volatile LONG SubmitComputeShaderDvaHigh;
    volatile LONG SubmitComputePointerDvaLow[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerDvaHigh[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerWalkStatus[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerPhysicalLow[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputePointerPhysicalHigh[AGXW_COMPUTE_DIAG_POINTER_COUNT];
    volatile LONG SubmitComputeWorkHead[AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS];
    volatile LONG SubmitComputeWorkTail[AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS];
    volatile LONG SubmitComputeWorkMeta[AGXW_COMPUTE_DIAG_WORK_META_WORDS];
    volatile LONG SubmitComputeMicroHead[AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS];
    volatile LONG SubmitComputePipelineCopyStatus;
    volatile LONG SubmitComputePipelineWord[
        AGXW_COMPUTE_DIAG_PIPELINE_WORDS];
    volatile LONG SubmitComputeCodeOffset;
    volatile LONG SubmitComputeCodeDvaLow;
    volatile LONG SubmitComputeCodeDvaHigh;
    volatile LONG SubmitComputeCodeWalkStatus;
    volatile LONG SubmitComputeCodePhysicalLow;
    volatile LONG SubmitComputeCodePhysicalHigh;
    volatile LONG SubmitComputeCodeCopyStatus;
    volatile LONG SubmitComputeCodeNonzeroWords;
    volatile LONG SubmitComputeCodeWord[AGXW_COMPUTE_DIAG_CODE_WORDS];
    /* Sticky first-render snapshot. Unlike the generic/compute record this is
     * not cleared by the image-copy submit which Honeykrisp emits immediately
     * after rendering. Generation is published last. */
    volatile LONG SubmitRenderGeneration;
    volatile LONG SubmitRenderVmId;
    volatile LONG SubmitRenderQueueId;
    volatile LONG SubmitRenderPipeMask;
    volatile LONG SubmitRenderEventSlot[3];
    volatile LONG SubmitRenderStartStamp[3];
    volatile LONG SubmitRenderTargetStamp[3];
    volatile LONG SubmitRenderFlags;
    volatile LONG SubmitRenderIspZlsPixels;
    volatile LONG SubmitRenderVdmBaseLow;
    volatile LONG SubmitRenderVdmBaseHigh;
    volatile LONG SubmitRenderVertexHelperBinary;
    volatile LONG SubmitRenderVertexHelperCfg;
    volatile LONG SubmitRenderVertexHelperDataLow;
    volatile LONG SubmitRenderVertexHelperDataHigh;
    volatile LONG SubmitRenderFragmentHelperBinary;
    volatile LONG SubmitRenderFragmentHelperCfg;
    volatile LONG SubmitRenderFragmentHelperDataLow;
    volatile LONG SubmitRenderFragmentHelperDataHigh;
    volatile LONG SubmitRenderBgUsc;
    volatile LONG SubmitRenderBgRsrcSpec;
    volatile LONG SubmitRenderEotUsc;
    volatile LONG SubmitRenderEotRsrcSpec;
    volatile LONG SubmitRenderPartialBgUsc;
    volatile LONG SubmitRenderPartialBgRsrcSpec;
    volatile LONG SubmitRenderPartialEotUsc;
    volatile LONG SubmitRenderPartialEotRsrcSpec;
    volatile LONG SubmitRenderDepthBaseLow;
    volatile LONG SubmitRenderDepthBaseHigh;
    volatile LONG SubmitRenderDepthStride;
    volatile LONG SubmitRenderStencilBaseLow;
    volatile LONG SubmitRenderStencilBaseHigh;
    volatile LONG SubmitRenderStencilStride;
    volatile LONG SubmitRenderZlsCtrlLow;
    volatile LONG SubmitRenderZlsCtrlHigh;
    volatile LONG SubmitRenderWidthPx;
    volatile LONG SubmitRenderHeightPx;
    volatile LONG SubmitRenderLayers;
    volatile LONG SubmitRenderSamples;
    volatile LONG SubmitRenderSampleSizeB;
    volatile LONG SubmitRenderUscBaseLow;
    volatile LONG SubmitRenderUscBaseHigh;
    volatile LONG SubmitRenderTvbBlockCount;
    volatile LONG SubmitRenderClustering;
    volatile LONG SubmitRenderTileCount;
    volatile LONG SubmitRenderTilesX;
    volatile LONG SubmitRenderTilesY;
    volatile LONG SubmitRenderPointerDvaLow[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerDvaHigh[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerWalkStatus[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerPhysicalLow[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderPointerPhysicalHigh[AGXW_RENDER_DIAG_POINTER_COUNT];
    volatile LONG SubmitRenderVdmCopyStatus;
    volatile LONG SubmitRenderVdmWord[AGXW_RENDER_DIAG_VDM_WORDS];
    volatile LONG SubmitRenderZeroFirstNonzero[
        AGXW_RENDER_DIAG_ZERO_ROLE_COUNT];
    volatile LONG SubmitRenderVertexWorkDvaLow;
    volatile LONG SubmitRenderVertexWorkDvaHigh;
    volatile LONG SubmitRenderFragmentWorkDvaLow;
    volatile LONG SubmitRenderFragmentWorkDvaHigh;
    volatile LONG SubmitRenderVertexWorkHead[AGXW_RENDER_DIAG_WORK_HEAD_WORDS];
    volatile LONG SubmitRenderFragmentWorkHead[AGXW_RENDER_DIAG_WORK_HEAD_WORDS];
    volatile LONG SubmitRenderVertexMicroHead[AGXW_RENDER_DIAG_MICRO_HEAD_WORDS];
    volatile LONG SubmitRenderFragmentMicroHead[AGXW_RENDER_DIAG_MICRO_HEAD_WORDS];
    volatile LONG SubmitRenderBlockDvaLow[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockDvaHigh[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockWalkStatus[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockPhysicalLow[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockPhysicalHigh[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockLeafLow[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockLeafHigh[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockCopyStatus[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockDeclaredWords[AGXW_RENDER_DIAG_BLOCK_COUNT];
    volatile LONG SubmitRenderBlockWord[AGXW_RENDER_DIAG_BLOCK_COUNT]
                                           [AGXW_RENDER_DIAG_BLOCK_WORDS];
    volatile LONG SubmitRenderPostGeneration;
    volatile LONG SubmitRenderPostSizeLow[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostSizeHigh[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostNonzeroWords[
        AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostFirstNonzero[
        AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostLastNonzero[
        AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostXor[AGXW_RENDER_DIAG_POST_ROLE_COUNT];
    volatile LONG SubmitRenderPostHash[AGXW_RENDER_DIAG_POST_ROLE_COUNT];

    /* WDDM scheduler completion ownership. DeviceLock serializes the Event,
     * queue-outcome and SubmissionFenceId ledgers. The Event transaction is
     * preallocated because accepted GPU work must remain completable even
     * under nonpaged-pool pressure. The spin-locked legacy FIFO retains every
     * paging fence if interrupt synchronization must be retried from DPC. */
    struct agxw_completion_store CompletionStore;
    struct agxw_completion_transaction CompletionTransaction;
    volatile LONG CompletionPoisoned;
    volatile LONG AcceptedSubmissionCount;
    /* Covers the DeviceLock-held gap from first reversible queue reservation
     * through durable owner publication or complete rollback. Preempt cannot
     * report idle while this count is nonzero. */
    volatile LONG SubmissionPublicationInFlight;
    volatile LONG LastCompletedFence;
    volatile LONG CompletionNotificationDrainOwner;
    volatile LONG ApplicationCompletionDrainOwner;
    KSPIN_LOCK LegacySchedulerLock;
    uint64_t LegacySchedulerNotifications[
        AGXW_LEGACY_NOTIFICATION_CAPACITY];
    ULONG LegacySchedulerHead;
    ULONG LegacySchedulerTail;
    ULONG LegacySchedulerCount;
    volatile LONG LegacySchedulerDrainOwner;
    /* CPU-virtual paging completes before SubmitCommandVirtual, but dxgmms2
     * attaches UpdateGpuVirtualAddress's monitored-fence signal immediately
     * after the paging submission returns. A short nonperiodic timer keeps
     * our synthetic DMA_COMPLETED terminal asynchronous, matching real GPU
     * execution and preventing completion from racing that attachment. */
    KTIMER SchedulerCompletionTimer;
    KDPC SchedulerCompletionTimerDpc;
    volatile LONG SchedulerCompletionTimerArmed;
    /* Firmware Event completion is independently pollable from mailbox RX.
     * Keep its short timer separate from the 500-ms VidMm quiet timer: a late
     * paging operation may extend that timer, but must never extend a live GPU
     * scheduler owner toward TDR. */
    KTIMER HardwareCompletionPollTimer;
    KDPC HardwareCompletionPollTimerDpc;
    volatile LONG HardwareCompletionPollTimerArmed;
    volatile LONG HardwareCompletionPollArmCount;
    volatile LONG HardwareCompletionPollFireCount;
    volatile LONG HardwareCompletionPollDrainCount;
    UINT PreemptNotifications[AGXW_LEGACY_NOTIFICATION_CAPACITY];
    ULONG PreemptNotificationHead;
    ULONG PreemptNotificationTail;
    ULONG PreemptNotificationCount;
    volatile LONG PreemptNotificationDrainOwner;

    /* --- one-boot VA-interlock triage ---
     * Dedicated cumulative census, mirrored as individual AgxwVa* REG_DWORD
     * values under the device driver key (AgxwWriteVaInterlockDiagnostics).
     * Unlike the single last-writer AgxwAdmissionTrace record, counters
     * cannot be overwritten into ambiguity.  All increments are DISPATCH-
     * safe; the registry flush runs only at PASSIVE via
     * AgxwVaDiagFlushIfDirty. */
    volatile LONG VaDiagDirty;
    volatile LONG VaDiagCcTotal;
    volatile LONG VaDiagCcSystemAdmit;
    volatile LONG VaDiagCcSystemRefuse;
    volatile LONG VaDiagCcNullAdmit;
    volatile LONG VaDiagCcNullRefuse;
    volatile LONG VaDiagCcUserAdmit;
    volatile LONG VaDiagCcOtherRefuse;
    volatile LONG VaDiagCcLastKernelFlags;
    volatile LONG VaDiagCcLastKernelNode;
    volatile LONG VaDiagCcLastKernelPrivSize;
    volatile LONG VaDiagUptCount;
    volatile LONG VaDiagUptZeroPageCount;
    volatile LONG VaDiagUptZeroPageLevel;
    volatile LONG VaDiagFlushTlbCount;
    volatile LONG VaDiagTokenCount;
    volatile LONG VaDiagByteFreeCount;
    volatile LONG VaDiagLastDmaPtrLow;
    volatile LONG VaDiagLastDmaSize;
    volatile LONG VaDiagPagingVirtCount;
    volatile LONG VaDiagPagingVirtLastFence;
    volatile LONG VaDiagPagingCompletedCount;
    volatile LONG VaDiagQcfCount;

    /* Per-operation census + UPDATE_PAGE_TABLE distinguisher capture.  This
     * driver negotiates WDDM 2.0 (static-asserted), so the monitored fence
     * Mesa's VA-interlock waits on signals via paging-packet COMPLETION
     * (DMA_COMPLETED), not the WDDM 2.2+ SIGNAL_MONITORED_FENCE op.  The open
     * question is what reliably separates the companion's byte-free UPT ops
     * (must emit a token so the packet submits and the fence signals) from the
     * CreateSynchronizationObject residency ops (must stay byte-free).  Capture
     * the VA / flags / allocation / process of the last byte-free vs last
     * tokened UPT so a robust rule can replace the address-alignment heuristic.
     * OpOther catches any unexpected operation code dxgmms2 sends. */
    volatile LONG VaDiagOpMapCount;
    volatile LONG VaDiagOpUnmapCount;
    volatile LONG VaDiagOpOtherCount;
    volatile LONG VaDiagOpOtherLastCode;
    volatile LONG VaDiagLastBfUptVaLow;
    volatile LONG VaDiagLastBfUptVaHigh;
    volatile LONG VaDiagLastBfUptFlags;
    volatile LONG VaDiagLastBfUptInfo;    /* (level<<24)|(mode<<16)|hasAlloc<<8|hasProc */
    volatile LONG VaDiagLastTokUptVaLow;
    volatile LONG VaDiagLastTokUptVaHigh;
    volatile LONG VaDiagLastTokUptFlags;
    volatile LONG VaDiagLastTokUptInfo;

    /* hSystemContext classification census (DeviceLock-serialized paths, but
     * counted with interlocked ops so a concurrent PASSIVE reader is safe).
     * DXGKARG_BUILDPAGINGBUFFER.hSystemContext is the driver's own
     * PAGXW_CONTEXT for the paging stream: the UpdateGpuVirtualAddress
     * companion is a SystemContext on an ORDINARY user device (token every op
     * so the packet submits and its monitored fence advances); the adapter-
     * global paging context is a SystemContext on the SYSTEM paging device
     * (keep byte-free / aligned-start, else CreateSynchronizationObject wedges).
     * Companion{Tok,Bf} should read Companion≈Tok, Bf≈0 once the rule holds. */
    volatile LONG VaDiagClsCompanionCount;
    volatile LONG VaDiagClsGlobalCount;
    volatile LONG VaDiagClsUnknownCount;
    volatile LONG VaDiagLastCompanionCtxLow;
    volatile LONG VaDiagLastGlobalCtxLow;
    volatile LONG VaDiagCompanionTokCount;
    volatile LONG VaDiagCompanionBfCount;

    /* Live SystemContext registry (DeviceLock).  Register/unregister at
     * Create/DestroyContext; BuildPagingBuffer classifies hSystemContext
     * against this set without ever dereferencing a possibly-freed context. */
    struct {
        PVOID Context;
        BOOLEAN IsCompanion;
    } PagingCtxReg[AGXW_PAGING_CTX_REG_CAP];
    ULONG PagingCtxRegCount;

    /* --- interrupt --- */
    ULONG InterruptMessageNumber;
} AGXW_ADAPTER, *PAGXW_ADAPTER;

#define AGXW_DEVICE_MAGIC 0x44565847u /* 'GXVD' */
#define AGXW_CONTEXT_MAGIC 0x54584347u /* 'GCXT' */
#define AGXW_PAGING_DMA_TOKEN_MAGIC 0x30504741u /* 'AGP0' */
#define AGXW_PAGING_DMA_TOKEN_VERSION 1u
#define AGXW_PAGING_DMA_TOKEN_SIZE 8u

typedef struct _AGXW_USER_UAT_STATE AGXW_USER_UAT_STATE,
                                    *PAGXW_USER_UAT_STATE;

typedef struct _AGXW_DEVICE {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    HANDLE RuntimeHandle;
    HANDLE KmdProcess;
    ULONG Pasid;
    ULONG CreateFlags;
    uint32_t VmId;
    ULONG OpenAllocationCount;
    ULONG SystemContextCount;
    ULONG InternalContextCount;
    BOOLEAN SystemProcessOwner;
    BOOLEAN SystemDevice;
    BOOLEAN GdiDevice;
    PAGXW_USER_UAT_STATE UserUatState;
} AGXW_DEVICE, *PAGXW_DEVICE;

#define AGXW_PROCESS_MAGIC 0x50585847u /* 'GXXP' */
#define AGXW_ADMISSION_TRACE_MAGIC 0x41584741u /* 'AGXA', little-endian */
#define AGXW_ADMISSION_TRACE_VERSION 1u
#define AGXW_ADMISSION_TRACE_VALUE_NAME L"AgxwAdmissionTrace"

enum agxw_admission_stage {
    AGXW_ADMISSION_CREATE_PROCESS = 1u,
    AGXW_ADMISSION_CREATE_DEVICE = 2u,
    AGXW_ADMISSION_CREATE_CONTEXT = 3u,
    AGXW_ADMISSION_DISPLAY_RESOURCE = 4u,
    AGXW_ADMISSION_DISPLAY_START = 5u,
    AGXW_ADMISSION_STANDARD_ALLOCATION = 6u,
    AGXW_ADMISSION_CREATE_ALLOCATION = 7u,
    AGXW_ADMISSION_OPEN_ALLOCATION = 8u,
    AGXW_ADMISSION_DESCRIBE_ALLOCATION = 9u
};

struct agxw_admission_trace {
    UINT32 Magic;
    UINT32 Version;
    UINT32 StructSize;
    UINT32 Stage;
    UINT32 Detail;
    INT32 Status;
    UINT32 Arg0;
    UINT32 Arg1;
    UINT32 Arg2;
    UINT32 Reserved;
};

_Static_assert(sizeof(struct agxw_admission_trace) == 40u,
               "admission telemetry ABI drift");

typedef struct _AGXW_PROCESS {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    struct _AGXW_PROCESS *Next;
    HANDLE DxgkProcess;
    ULONG Flags;
    ULONG Pasid;
    ULONG NumPasid;
    ULONG DeviceReferences;
    uint64_t RootPhysicalAddress;
    UINT RootEntries;
} AGXW_PROCESS, *PAGXW_PROCESS;

typedef struct _AGXW_CONTEXT {
    ULONG Magic;
    PAGXW_ADAPTER Adapter;
    PAGXW_DEVICE Device;
    HANDLE RuntimeHandle;
    uint32_t ContextId;
    uint32_t Generation;
    BOOLEAN SystemContext;
    BOOLEAN InternalContext;
} AGXW_CONTEXT, *PAGXW_CONTEXT;

/* Immutable submit snapshot. The CPU aliases in Rings remain valid only
 * while DeviceLock is held; no caller may cache them past that boundary. */
typedef struct _AGXW_SUBMIT_CONTEXT_VIEW {
    uint32_t ContextId;
    uint32_t ContextGeneration;
    uint32_t QueueGeneration;
    uint32_t VmId;
    uint32_t Priority;
    uint32_t Reserved;
    uint64_t UscExecBase;
    struct ntasi_agx_g14x_queue_backing_config Queue;
    struct agxw_queue_buffer_materialized Buffer;
    struct ntasi_agx_event_backing_config Events;
    struct ntasi_agx_submission_ring_live Rings;
} AGXW_SUBMIT_CONTEXT_VIEW, *PAGXW_SUBMIT_CONTEXT_VIEW;

enum agxw_start_mode AgxwReadStartMode(_In_ DEVICE_OBJECT *PhysicalDeviceObject);
VOID AgxwWriteProbeResult(_In_ DEVICE_OBJECT *PhysicalDeviceObject,
                          _In_ const struct agxw_probe_result *Result);
VOID AgxwCapturePagingDiagnostics(
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ struct agxw_paging_diagnostics *Diagnostics);
VOID AgxwWritePagingDiagnostics(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_paging_diagnostics *Diagnostics);
VOID AgxwWriteVaInterlockDiagnostics(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ PAGXW_ADAPTER Adapter);
VOID AgxwVaDiagFlushIfDirty(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwWriteFirstFullStartResult(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_full_start_result *Result);
VOID AgxwWriteFirmwareBootTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_firmware_boot_trace *Trace);
VOID AgxwWriteAscBootTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ const struct agxw_asc_boot_trace *Trace);
VOID AgxwWriteAdmissionTrace(
    _In_ DEVICE_OBJECT *PhysicalDeviceObject,
    _In_ UINT32 Stage,
    _In_ UINT32 Detail,
    _In_ NTSTATUS Status,
    _In_ UINT32 Arg0,
    _In_ UINT32 Arg1,
    _In_ UINT32 Arg2);
VOID AgxwInitializeDisplayAllocationTrace(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwWriteDisplayAllocationTrace(
    _In_ PAGXW_ADAPTER Adapter);

/* Escape handling lives in its own file so the two supported operations stay
 * visibly separate from the DDI table. */
NTSTATUS AgxwEscape(_In_ PAGXW_ADAPTER Adapter,
                    _In_ CONST DXGKARG_ESCAPE *Escape);

/* AppleAgxWddmMemory.c -- the first Stage-2 DDIs. Allocation creation is
 * contract-complete but gated on a hardware-prepared adapter; caps-probe mode
 * can never manufacture a usable allocation. */
NTSTATUS AgxwCreateAllocation(
    _In_ HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEALLOCATION *pCreateAllocation);
NTSTATUS AgxwDestroyAllocation(
    _In_ HANDLE hAdapter,
    _In_ CONST DXGKARG_DESTROYALLOCATION *pDestroyAllocation);
NTSTATUS AgxwDescribeAllocation(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_DESCRIBEALLOCATION *pDescribeAllocation);
NTSTATUS AgxwOpenAllocation(
    _In_ HANDLE hDevice,
    _In_ CONST DXGKARG_OPENALLOCATION *pOpenAllocation);
NTSTATUS AgxwCloseAllocation(
    _In_ HANDLE hDevice,
    _In_ CONST DXGKARG_CLOSEALLOCATION *pCloseAllocation);
BOOLEAN AgxwGetAllocationPagingPlan(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _Out_ struct agxw_allocation_plan *Plan);
NTSTATUS AgxwPrepareAllocationLeafShadowLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _In_ uint64_t AllocationOffset,
    _In_reads_(4) const struct agxw_dxgk_pte *Source,
    _In_ uint64_t DriverProtection,
    _Out_ uint64_t *EncodedPte);
NTSTATUS AgxwPrepareAllocationLeafShadow64KLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _In_ uint64_t AllocationOffset,
    _In_ const struct agxw_dxgk_pte *Source,
    _In_ uint64_t DriverProtection,
    _Out_writes_(4) uint64_t *EncodedPtes);
/* Resolve one physical AGX leaf back to the allocation shadow that owns it.
 * Submit obtains this address from the live per-VM UAT walk, so these helpers
 * never scan/copy unrelated processes or allocations. DeviceLock is held. */
NTSTATUS AgxwSyncAllocationShadowPhysicalForGpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress);
NTSTATUS AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ uint64_t PhysicalAddress);
NTSTATUS AgxwSyncAllocationsForCpuLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ BOOLEAN LastOutstandingSubmission);
/* Full-coverage source->shadow gather before a submit (DeviceLock held). */
NTSTATUS AgxwSyncAllocationsToShadowLocked(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwAcquireAllocationShadowSubmission(
    _Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwReleaseAllocationShadowSubmission(
    _Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCopyAllocationShadowToBufferLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _Out_writes_bytes_(Length) PVOID Destination,
    _In_ SIZE_T Length);
BOOLEAN AgxwReferenceDisplayAllocation(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle,
    _Out_ PAGXW_DISPLAY_ALLOCATION_VIEW View);
VOID AgxwDereferenceDisplayAllocation(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE AllocationHandle);
NTSTATUS AgxwCopyDisplayAllocationToFrameBuffer(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_ALLOCATION_VIEW *View);
VOID AgxwInitializeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwStartDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQuiesceDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwFinalizeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwQueueDisplayFlipWorker(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwControlDisplayVsync(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ DXGK_INTERRUPT_TYPE InterruptType,
    _In_ BOOLEAN EnableInterrupt);
NTSTATUS AgxwGetScanLine(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETSCANLINE *Args);
NTSTATUS AgxwSetVidPnSourceAddress(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEADDRESS *Args);

/* AppleAgxWddmRender.c -- UTM-style classic command-to-DMA translation.
 * Hardware publication remains exclusively in SubmitCommandVirtual. */
NTSTATUS AgxwRender(_In_ HANDLE hContext,
                    _Inout_ DXGKARG_RENDER *pRender);
NTSTATUS AgxwPresent(_In_ HANDLE hContext,
                     _Inout_ DXGKARG_PRESENT *pPresent);

/* AppleAgxWddmPaging.c -- immediate CPU-virtual WDDM 2 page-table updates
 * and explicit per-ASID TLB invalidation. */
NTSTATUS AgxwBuildPagingBuffer(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_BUILDPAGINGBUFFER *pBuildPagingBuffer);
NTSTATUS AgxwInitializePagingState(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDestroyPagingState(_Inout_ PAGXW_ADAPTER Adapter);
/* Live SystemContext registry maintenance.  Both must be called with
 * DeviceLock held (Create/DestroyContext hold it via AgxwContextLock, which is
 * the same push lock BuildPagingBuffer takes via AgxwPagingLock). */
VOID AgxwPagingRegisterSystemContextLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ PVOID Context,
    _In_ BOOLEAN IsCompanion);
VOID AgxwPagingUnregisterSystemContextLocked(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ PVOID Context);
/* DeviceLock must be held after all devices/VMs for ProcessHandle are gone. */
VOID AgxwReleasePageTableShadowsForProcessLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
/* DeviceLock must be held. Resolves Segment0 directly and Segment1 only
 * through the live aperture MDL ledger. */
BOOLEAN AgxwResolveGpuPhysicalAddressLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ CONST D3DGPU_PHYSICAL_ADDRESS *Address,
    SIZE_T Length,
    _In_opt_ HANDLE OwnerProcess,
    _Out_ uint64_t *PhysicalAddress);
BOOLEAN AgxwResolveGpuCpuPageLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint64_t PhysicalAddress,
    _Out_ uint64_t *CpuCookie);
/* DeviceLock must be held. Unlike the table-only resolver above, this span
 * resolver deliberately includes live allocation MDLs and is used only to
 * read a UAT-proven submission payload. */
BOOLEAN AgxwResolveGpuReadbackCpuSpanLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint64_t PhysicalAddress,
    SIZE_T Length,
    _Out_ uint64_t *CpuCookie);

/* AppleAgxWddmDevice.c -- one WDDM device per real user UAT context. */
NTSTATUS AgxwCreateDevice(_In_ HANDLE hAdapter,
                          _Inout_ DXGKARG_CREATEDEVICE *pCreateDevice);
NTSTATUS AgxwDestroyDevice(_In_ HANDLE hDevice);
/* Both process helpers require the caller to hold Adapter->DeviceLock. This
 * permits pointer-identity validation without dereferencing an opaque handle
 * and makes process destruction atomic with device/paging use. */
BOOLEAN AgxwProcessHandleValid(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessDeviceCompatible(
    _In_ PAGXW_ADAPTER Adapter,
    _In_opt_ HANDLE ProcessHandle,
    ULONG Pasid);
BOOLEAN AgxwProcessDeviceReferenceLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    ULONG Pasid,
    _Out_ BOOLEAN *SystemProcessOwner);
BOOLEAN AgxwProcessDeviceDereferenceLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle);
BOOLEAN AgxwProcessRootSnapshotLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    ULONG Pasid,
    _Out_ uint64_t *RootPhysicalAddress,
    _Out_ UINT *RootEntries);
BOOLEAN AgxwProcessRootPublishFromPagingLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ HANDLE ProcessHandle,
    uint64_t RootPhysicalAddress,
    UINT RootEntries);

/* AppleAgxWddmProcess.c -- WDDM process handles and VidMm root publication. */
NTSTATUS AgxwCreateProcess(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_CREATEPROCESS *pArgs);
NTSTATUS AgxwDestroyProcess(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST HANDLE hKmdProcess);
SIZE_T AgxwGetRootPageTableSize(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_GETROOTPAGETABLESIZE *pArgs);
VOID AgxwSetRootPageTable(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SETROOTPAGETABLE *pSetPageTable);

/* AppleAgxWddmContext.c -- one WDDM context per real persistent AGX queue. */
NTSTATUS AgxwCreateContext(_In_ HANDLE hDevice,
                           _Inout_ DXGKARG_CREATECONTEXT *pCreateContext);
NTSTATUS AgxwDestroyContext(_In_ HANDLE hContext);
/* Acquires DeviceLock internally; callers must resolve before taking it. */
BOOLEAN AgxwResolveContextVmId(_In_ HANDLE hContext,
                               _In_ PAGXW_ADAPTER Adapter,
                               _Out_ uint32_t *VmId);
/* DeviceLock is the sole queue-lifetime/ledger lock today: there is no
 * independent QueueLock. SubmitCommandVirtual acquires DeviceLock exclusive,
 * resolves this view, and retains the lock through ledger reservation, ring
 * mutation/publication and AgxwQueueMarkFirmwareObserved. If a QueueLock is
 * introduced later, the only legal nesting is DeviceLock -> QueueLock. */
NTSTATUS AgxwResolveSubmitContextLocked(
    _In_ HANDLE hContext,
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ PAGXW_SUBMIT_CONTEXT_VIEW View);

/* AppleAgxWddmQueue.c -- persistent context queue/UAT backing. */
NTSTATUS AgxwInitializeQueueBackend(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwEnableQueueBackend(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwQueueBackendReleaseHeaps(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwDestroyQueueBackend(_Inout_ PAGXW_ADAPTER Adapter);
/* Caller holds DeviceLock. SubmitCommandVirtual calls this only after the
 * first RunWorkQueue transport send for this exact ledger generation. */
NTSTATUS AgxwQueueMarkFirmwareObserved(_Inout_ PAGXW_ADAPTER Adapter,
                                      uint32_t ContextId,
                                      uint32_t QueueGeneration);
NTSTATUS AgxwQueueResolveSubmitViewLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t VmId,
    uint32_t ContextGeneration,
    uint32_t Priority,
    uint64_t UscExecBase,
    _Out_ PAGXW_SUBMIT_CONTEXT_VIEW View);
NTSTATUS AgxwQueueQueryPriorEventsLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    _Out_writes_(2) bool PriorEvents[2]);
NTSTATUS AgxwQueuePredictInitBufferLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t RequiredBlocks,
    _Out_ BOOLEAN *NeedInitBuffer);
NTSTATUS AgxwQueueEnsureTvbForRenderLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t RequiredBlocks,
    _Out_ BOOLEAN *Grew);
NTSTATUS AgxwQueueSceneBeginLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    _Out_ uint32_t *Slot,
    _Out_ BOOLEAN *Rebind);
NTSTATUS AgxwQueueSceneCompleteLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint32_t Slot);
NTSTATUS AgxwQueueSceneInvalidateLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration);
uint64_t AgxwQueueTpcCurrentSizeLocked(
    _In_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration);
NTSTATUS AgxwQueueTpcPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken,
    uint64_t RequiredSize,
    _In_opt_ const struct ntasi_agx_vm_heap_transaction_allocation
        *NewAllocation,
    _Out_ struct ntasi_agx_vm_heap_transaction_allocation *Selected);
NTSTATUS AgxwQueueTpcAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken);
NTSTATUS AgxwQueueTpcPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken);
NTSTATUS AgxwQueueTpcCompleteLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint32_t ContextId,
    uint32_t QueueGeneration,
    uint64_t SubmissionToken);
/* DeviceLock-held, PASSIVE_LEVEL submission backing transaction. The opaque
 * object owns global + per-VM heap reservations and their CPU aliases until
 * abort or completion retirement. */
NTSTATUS AgxwQueueSubmitBackingPrepareLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DEVICE Device,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _In_ const struct agxw_submit_transaction *Transaction,
    _In_reads_(NTASI_AGX_SUBMIT_MAX_HW_COMMANDS)
        const uint32_t SceneSlot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS],
    uint64_t SceneMask,
    uint64_t RebindMask,
    _Outptr_ PAGXW_SUBMIT_BACKING *Backing);
const struct ntasi_agx_submission_binding_set *
AgxwQueueSubmitBackingBindingsLocked(
    _In_ const AGXW_SUBMIT_BACKING *Backing);
NTSTATUS AgxwQueueSubmitBackingAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingRetireLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingAttachTokenLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing,
    _In_ const struct agxw_submit_transaction *Transaction);
/* The operation transaction owns initdata.pending_submissions from the
 * accepted KickFW until completion retires this exact token. Attach prepares
 * it; acquire is idempotent across provably-prewrite mailbox backpressure. */
NTSTATUS AgxwQueueSubmitBackingOperationAcquireLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_SUBMIT_BACKING Backing);
NTSTATUS AgxwQueueSubmitBackingRetireTokenLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint64_t Token);
NTSTATUS AgxwQueueSubmitTransactionReserveLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Submit,
    _In_reads_(NTASI_AGX_QUEUE_PIPE_COUNT)
        const uint32_t CommandCount[NTASI_AGX_QUEUE_PIPE_COUNT],
    _Inout_ struct agxw_submit_transaction *Transaction);
NTSTATUS AgxwQueueSubmitTransactionMaterializeLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_SUBMIT_CONTEXT_VIEW *View,
    _In_ const struct ntasi_agx_submit_plan *Submit,
    _In_ const struct ntasi_agx_submission_memory_plan *Memory,
    _In_ const AGXW_SUBMIT_BACKING *Backing,
    _Inout_ struct agxw_submit_transaction *Transaction);
NTSTATUS AgxwQueueSubmitTransactionAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    BOOLEAN LiveVisibility);
NTSTATUS AgxwQueueSubmitTransactionArmLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    uint64_t SubmissionFenceId,
    BOOLEAN BackingDurable,
    BOOLEAN SchedulerFenceOwned);
NTSTATUS AgxwQueueSubmitTransactionPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    BOOLEAN LiveRingVisible,
    BOOLEAN TransportAccepted,
    BOOLEAN CompletionRouteReady);
/* Accepted/uncertain transport cannot be rolled back. This allocation-free
 * fallback terminalizes the exact armed record, commits its reserved counter,
 * and retains all token backing for the normal fault-notification retirement
 * path. */
NTSTATUS AgxwQueueSubmitTransactionFailIrreversibleLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_submit_transaction *Transaction,
    enum ntasi_agx_queue_fault Fault);
NTSTATUS AgxwQueuePublicationThresholdLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_submit_transaction *Transaction,
    _Outptr_result_bytebuffer_(*Size) uint8_t **Data,
    _Out_ SIZE_T *Size);
NTSTATUS AgxwQueuePublicationBoundaryLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_submit_transaction *Transaction,
    enum ntasi_agx_publication_boundary Boundary,
    uint8_t PipeMask);
int AgxwQueueCompletionEventPrepareLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_event_channel_live *Live,
    _In_ const struct agxw_completion_store *CompletionStore,
    _Inout_ struct agxw_completion_transaction *Transaction);
NTSTATUS AgxwQueueCaptureCompletionProgressLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ const struct agxw_completion_transaction *Transaction);
int AgxwQueueCompletionEventApplyLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct ntasi_agx_event_channel_live *Live,
    _Inout_ struct agxw_completion_store *CompletionStore,
    _Inout_ struct agxw_completion_transaction *Transaction);
int AgxwQueueCompletionNotificationBeginLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_completion_store *CompletionStore,
    _Out_ struct agxw_completion_notification *Notification);
int AgxwQueueCompletionNotificationCommitLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_completion_store *CompletionStore,
    _In_ const struct agxw_completion_notification *Notification);
int AgxwQueueCompletionFailAllLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    enum ntasi_agx_queue_fault Fault);
NTSTATUS AgxwQueueCompletionStampViewLocked(
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ struct ntasi_agx_event_drain_buffer *FirmwareStamps);
NTSTATUS AgxwQueueVmHeapDestroyLocked(_Inout_ PAGXW_DEVICE Device);

/* AppleAgxWddmSubmit.c -- WDDM 2 GPU-VA command fetch/preflight. */
NTSTATUS AgxwSubmitCommandVirtual(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMANDVIRTUAL *pSubmitCommand);

/* AppleAgxWddmCompletion.c -- scheduler notification and the legacy paging
 * submission acknowledgement required by CPU-virtual BuildPagingBuffer. */
NTSTATUS AgxwPatch(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PATCH *pPatch);
NTSTATUS AgxwSubmitCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_SUBMITCOMMAND *pSubmitCommand);
NTSTATUS AgxwPreemptCommand(
    _In_ CONST HANDLE hAdapter,
    _In_ CONST DXGKARG_PREEMPTCOMMAND *pPreemptCommand);
NTSTATUS AgxwQueryCurrentFence(
    _In_ CONST HANDLE hAdapter,
    _Inout_ DXGKARG_QUERYCURRENTFENCE *pCurrentFence);
NTSTATUS AgxwCompletionNotifyScheduler(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct agxw_completion_notification *Notification);
BOOLEAN AgxwCompletionQueueDpc(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionInitializeDeferred(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionCancelDeferred(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionNotePagingActivity(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionRetryLegacyNotification(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwCompletionRetryPreemptNotification(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwCompletionEnqueueImmediateFence(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT SubmissionFenceId,
    BOOLEAN Fault);
/* PASSIVE_LEVEL, DeviceLock held. Legal only after verified ASC STOP and
 * mailbox quiescence; TDR/dxgkrnl owns and discards the scheduler fence state. */
NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwCompletionDrainApplicationRing(
    _Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwCompletionOwnerRegisterLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const struct ntasi_agx_queue_reservation *Reservation,
    UINT SubmissionFenceId,
    _Out_ UINT *OwnerSlot);
NTSTATUS AgxwCompletionOwnerArmLocked(
    _Inout_ PAGXW_ADAPTER Adapter,
    UINT OwnerSlot,
    _In_ const struct ntasi_agx_queue_reservation *Reservation);
NTSTATUS AgxwCompletionOwnerUnarmLocked(
    _Inout_ PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token);
NTSTATUS AgxwCompletionOwnerAbortLocked(
    _Inout_ PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token);
NTSTATUS AgxwCompletionOwnerPublishLocked(
    _Inout_ PAGXW_ADAPTER Adapter, UINT OwnerSlot, uint64_t Token);
NTSTATUS AgxwCompletionOwnerLiveLocked(
    _In_ PAGXW_ADAPTER Adapter,
    UINT OwnerSlot,
    _In_ const struct ntasi_agx_queue_reservation *Reservation,
    _Out_ struct ntasi_agx_publication_owner_live *Owner);

/* AppleAgxWddmUat.c -- NT physical-root/TTBAT/TLBI platform for UserUat. */
VOID AgxwInitializeUserUat(_Inout_ PAGXW_ADAPTER Adapter);
VOID AgxwInitializeContext0(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwInitializeUserUatDevice(_Inout_ PAGXW_DEVICE Device);
NTSTATUS AgxwConfigureUserUatVmLocked(_Inout_ PAGXW_ADAPTER Adapter,
                                      uint32_t VmId);
BOOLEAN AgxwResolveUserUatCpuSpanLocked(
    _In_ PAGXW_ADAPTER Adapter, uint32_t VmId,
    uint64_t PhysicalAddress, SIZE_T Length,
    _Out_ uint64_t *CpuCookie);
NTSTATUS AgxwEnsureUserUatConfiguredLocked(
    _Inout_ PAGXW_DEVICE Device);
BOOLEAN AgxwUserUatDeviceCanDestroyLocked(_In_ PAGXW_DEVICE Device);
NTSTATUS AgxwDestroyUserUatDeviceLocked(_Inout_ PAGXW_DEVICE Device);
/* PASSIVE_LEVEL; caller holds Adapter->DeviceLock. Caller retains physical
 * page ownership. Only missing intermediate tables are KMD-owned, and any
 * failed map rolls back all PTEs/tables before an exact-ASID TLBI. */
NTSTATUS AgxwUserUatMapPagesLocked(
    _Inout_ PAGXW_DEVICE Device, uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages,
    SIZE_T PageCount,
    _In_ const struct ntasi_agx_uat_prot *Protection);
NTSTATUS AgxwUserUatUnmapPagesLocked(
    _Inout_ PAGXW_DEVICE Device, uint64_t DeviceAddress,
    SIZE_T PageCount);
int32_t AgxwAcquireKernelUat(_In_ void *Context);
int32_t AgxwReleaseKernelUat(_In_ void *Context);
NTSTATUS AgxwKernelUatMapPages(
    _Inout_ PAGXW_ADAPTER Adapter, uint64_t DeviceAddress,
    _In_reads_(PageCount) const uint64_t *PhysicalPages,
    SIZE_T PageCount, AGXW_KERNEL_PROTECTION Protection);
NTSTATUS AgxwKernelUatUnmapPages(
    _Inout_ PAGXW_ADAPTER Adapter, uint64_t DeviceAddress,
    SIZE_T PageCount);

/* AppleAgxWddmRtkit.c -- NT pages + context-0 map platform and the RTKit
 * HardwareOps lifetime. */
int32_t AgxwAcquireRtkitTransport(_In_ void *Context);
int32_t AgxwReleaseRtkitTransport(_In_ void *Context);
int32_t AgxwAcquireFirmwareHandoff(_In_ void *Context);
int32_t AgxwReleaseFirmwareHandoff(_In_ void *Context);
int32_t AgxwEnablePowerAuto(_In_ void *Context);
int32_t AgxwCommitPower(_In_ void *Context);
VOID AgxwInitializeFirmwareHandoff(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwMailboxRingPop(_Inout_ PAGXW_ADAPTER Adapter,
                           _Out_ struct ntasi_asc_message *Message);
VOID AgxwMailboxQueueWorker(_Inout_ PAGXW_ADAPTER Adapter);
BOOLEAN AgxwMailboxReceiveRaw(_Inout_ PAGXW_ADAPTER Adapter,
                              _Out_ struct ntasi_asc_message *Message);
VOID AgxwAscBootTraceCaptureTerminal(_Inout_ PAGXW_ADAPTER Adapter);
NTSTATUS AgxwConfigureUserUatKernelRoot(
    _Inout_ PAGXW_ADAPTER Adapter,
    uint64_t KernelTtbr1Physical);
NTSTATUS AgxwUnconfigureUserUatKernelRoot(_Inout_ PAGXW_ADAPTER Adapter);

/* AppleAgxWddmHardware.c -- the translated-resource/carveout/aperture/
 * interrupt/PMGR/ASC/context-0/RTKit/firmware implementation of FULL-mode
 * HardwareOps. Default disabled/caps-probe modes remain hardware-inert; FULL
 * is an explicit, hardware-gated opt-in. */
VOID AgxwInitializeHardwareBackend(_Inout_ PAGXW_ADAPTER Adapter);

/* Adapter capability reporting: DXGK_DRIVERCAPS, DXGK_GPUMMUCAPS,
 * DXGK_PAGE_TABLE_LEVEL_DESC, DXGK_QUERYSEGMENTOUT4 and the identity blob. */
NTSTATUS AgxwQueryAdapterInfo(_In_ PAGXW_ADAPTER Adapter,
                              _In_ CONST DXGKARG_QUERYADAPTERINFO *Query);

#endif /* APPLE_AGX_WDDM_H */
