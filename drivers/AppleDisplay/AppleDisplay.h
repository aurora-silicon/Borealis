/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_H
#define ASI_APPLE_DISPLAY_H

/*
 * AppleDisplay: WDDM 1.2 kernel-mode display-only driver (KMDOD) for the
 * J414s (MacBook Pro 14" M2 Pro, T6020) inherited framebuffer --
 * rung (a) of docs/j414s-display-driver.md.
 *
 * STATUS: hardware reached a 0.3.7 problem-43 StartDevice failure; the exact
 * v3 postmortem is pending, with separate-adapter POST ownership the leading
 * source-audit hypothesis. The 0.3.9 retained-DART fallback and durable start
 * telemetry compile and are host-tested but still await hardware proof.
 *
 * The driver binds ACPI\NTAS0070 (proposed ACPI display device, see
 * integration/hardware/m2-pro/display/) and takes over the boot
 * framebuffer via the documented POST-display path when available. If the
 * OS has no POST record for this separate adapter, a resource-backed instance
 * accepts exactly one read-only-discovered physical run shared by retained
 * DCP SID5 and DISP0 SID0 roots. The packaged default sends no DCP traffic;
 * a device software-key gate can activate polling RTKit/AFK/iboot later.
 */

#include <ntddk.h>
#include <dispmprt.h>

#include "AppleDisplayModeCore.h"
#include "AppleDisplayEdidCore.h"
#include "AppleDisplayPresentCore.h"
#include "AppleDisplayScanoutMapCore.h"
#include "AppleDisplayScanoutStateCore.h"
#include "AppleDisplayIsrCore.h"
#include "AppleDisplayGpuInterface.h"
#include "AppleDisplayDiagnostics.h"
#include "AppleDisplayStartTelemetry.h"
#include "AppleDisplayDcpPlatform.h"

#define APPLE_DISPLAY_POOL_TAG 'psiD' /* 'Disp' */
#define APPLE_DISPLAY_SCANOUT_POOL_TAG 'ocSD' /* 'DSco' */

/* Single source, single target, single child: the internal panel. */
#define APPLE_DISPLAY_VIDPN_SOURCE_COUNT 1u
#define APPLE_DISPLAY_CHILD_COUNT        1u
#define APPLE_DISPLAY_CHILD_UID          0u
#define APPLE_DISPLAY_VIDPN_SOURCE_ID     0u
#define APPLE_DISPLAY_VIDPN_TARGET_ID     0u

typedef struct _APPLE_DISPLAY_SCANOUT {
    LIST_ENTRY ListEntry;
    struct asi_disp_scanout_mapping Mapping;
    uint32_t Width;
    uint32_t Height;
    uint32_t Stride;
    uint32_t Format;
    uint64_t LastPresentedEpoch;
} APPLE_DISPLAY_SCANOUT, *PAPPLE_DISPLAY_SCANOUT;

typedef struct apple_display_debug_snapshot APPLE_DISPLAY_DEBUG_SNAPSHOT,
    *PAPPLE_DISPLAY_DEBUG_SNAPSHOT;

typedef struct _APPLE_DISPLAY_DEVICE {
    PDEVICE_OBJECT PhysicalDeviceObject;
    DXGKRNL_INTERFACE DxgkInterface;
    DXGK_DEVICE_INFO DeviceInfo;

    /* Optional exact J414s DCP/DART platform resources. */
    APPLE_DISPLAY_DCP_PLATFORM DcpPlatform;

    /* Inherited framebuffer, from DxgkCbAcquirePostDisplayOwnership. */
    DXGK_DISPLAY_INFORMATION PostDisplayInfo;
    BOOLEAN PostDisplayOwned;
    BOOLEAN InheritedFallbackActive;
    struct apple_display_start_telemetry_v1 StartTelemetry;

    /* CPU mapping of the scanout (write-combined). */
    VOID *FrameBufferVa;
    SIZE_T FrameBufferLength;
    struct asi_disp_surface FrameBuffer;

    /* Synthesized EDID (byte-identical to Mu SimpleFbDxe's, host-tested). */
    UINT8 Edid[ASI_DISP_EDID_SIZE];
    struct asi_disp_timing NativeTiming;

    /* Current VidPN state. */
    BOOLEAN SourceVisible;
    D3DDDI_VIDEO_PRESENT_SOURCE_ID CommittedSourceId;
    BOOLEAN Committed;
    BOOLEAN FullscreenPresentPending;
    /* D3DKMDT_VIDPN_PRESENT_PATH_ROTATION, atomically published because the
     * bugcheck callbacks cannot take DcpRuntimeLock. */
    volatile LONG CurrentRotation;
    DEVICE_POWER_STATE AdapterPowerState;

    /* Outstanding users of GUID_APPLE_DISPLAY_GPU_INTERFACE. */
    volatile LONG InterfaceReferenceCount;

    /* Serializes all polling DCP traffic and both dynamic DART allocators.
     * ScanoutList contains only validated opaque v2 handles. */
    FAST_MUTEX DcpRuntimeLock;
    LIST_ENTRY ScanoutList;
    struct asi_disp_scanout_state ScanoutState;

    /* Inbound DCP mailbox traffic captured at DIRQL and drained by the DPC.
     * Single-producer (ISR) / single-consumer (DPC); no lock, by construction.
     * Only ever populated on a firmware build that publishes the interrupts,
     * which is not the default -- see docs/j414s-display-driver.md SS7. */
    struct asi_disp_isr_ring IsrRing;
    /* Every ISR entry, including those that turn out not to be ours. Non-zero
     * is the single fact that answers "are these AIC lines deliverable to a
     * display-only miniport at all", which no amount of offline work can. */
    volatile ULONG IsrEntries;
    /* Entries where the I2A FIFO was empty: one of the four non-inbound lines
     * (932/933/934) fired, or the polling path had already drained it. */
    volatile ULONG IsrEntriesNotOurs;
    volatile ULONG IsrMessagesObserved;
    volatile ULONG IsrLastEndpoint;

    /* True only after an opt-in, fully successful RTKit/iboot takeover. */
    BOOLEAN DcpTakeoverActive;
    BOOLEAN Started;
} APPLE_DISPLAY_DEVICE, *PAPPLE_DISPLAY_DEVICE;

DRIVER_INITIALIZE DriverEntry;

/* DxgkDdi* prototypes live in AppleDisplay.c only; nothing else links
 * against this module. */

#endif
