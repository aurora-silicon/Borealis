/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_RTKIT_PLATFORM_H
#define ASI_APPLE_DISPLAY_RTKIT_PLATFORM_H

#include <ntddk.h>

#include "AppleDisplayDartPlatform.h"
#include "AppleDisplaySwapCore.h"
#include "../AppleDcp/AppleDcpDcpepRuntimeCore.h"
#include "../AppleDcp/AppleDcpAfkTransportCore.h"
#include "../AppleDcp/AppleDcpIbootRuntimeCore.h"
#include "../AppleDcp/AppleDcpIbootPolicyCore.h"
#include "../AppleDcp/AppleDcpRtkitTransportCore.h"

#define APPLE_DISPLAY_ASC_POLL_LIMIT 4096u
#define APPLE_DISPLAY_RTKIT_POLL_LIMIT 4096u
#define APPLE_DISPLAY_HPD_RETRY_COUNT 20u

enum apple_display_dcp_boot_stage {
    APPLE_DISPLAY_DCP_BOOT_NOT_STARTED = 0,
    APPLE_DISPLAY_DCP_BOOT_RTKIT = 1,
    APPLE_DISPLAY_DCP_BOOT_ENDPOINT = 2,
    APPLE_DISPLAY_DCP_BOOT_AFK_START = 3,
    APPLE_DISPLAY_DCP_BOOT_AFK_HANDSHAKE = 4,
    APPLE_DISPLAY_DCP_BOOT_SERVICE = 5,
    APPLE_DISPLAY_DCP_BOOT_POWER = 6,
    APPLE_DISPLAY_DCP_BOOT_HPD = 7,
    APPLE_DISPLAY_DCP_BOOT_TIMING = 8,
    APPLE_DISPLAY_DCP_BOOT_COLOR = 9,
    APPLE_DISPLAY_DCP_BOOT_SET_MODE = 10,
    APPLE_DISPLAY_DCP_BOOT_SET_SURFACE = 11,
    APPLE_DISPLAY_DCP_BOOT_READY = 12,
};

typedef VOID (*PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK)(
    _In_opt_ PVOID Context,
    _In_ const struct asi_disp_swap_event *Event);

typedef struct _APPLE_DISPLAY_RTKIT_PLATFORM {
    PUCHAR CpuRegisters;
    SIZE_T CpuRegisterLength;
    PUCHAR MailboxRegisters;
    SIZE_T MailboxRegisterLength;
    PAPPLE_DISPLAY_DART_PLATFORM Dart;
    struct ntasi_asc_transport Asc;
    struct asi_dcp_rtkit_transport Transport;
    struct asi_dcp_afk_transport IbootAfk;
    struct asi_dcp_iboot_runtime Iboot;
    struct asi_dcp_dcpep_runtime Dcpep;
    struct ntasi_rtkit_shared_buffer DcpepShared;
    /*
     * Swap lifetime and retirement state, fed by the dcpep callbacks D589
     * (complete) and D592 (abort). While the mailbox is polled these are
     * updated from inside a dcpep call on the submitting thread; once the
     * mailbox interrupt is connected they move to the DPC. See
     * docs/j414s-display-driver.md SS4 and SS7.
     */
    struct asi_disp_swap_tracker Swap;
    PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK SwapEventCallback;
    PVOID SwapEventContext;
    /*
     * The observed D589 input length and which candidate layout it matched.
     * This is the single most valuable datum a hardware run can produce: it
     * resolves the m1n1/Asahi payload conflict outright
     * (docs/j414s-display-driver.md SS9.2). Zero means no D589 has ever been
     * seen, which is itself the answer to "is the completion path live?".
     */
    uint32_t SwapCompleteInputSize;
    uint32_t SwapCompleteLayout;
    uint32_t SwapId;
    uint32_t TimingCount;
    uint32_t ColorCount;
    /* Exact 16.16 rate copied from the firmware timing entry accepted by
     * SET_MODE.  Zero means no timing is currently selected. */
    uint32_t SelectedTimingFps16_16;
    uint64_t SurfaceDva;
    uint32_t SurfaceStride;
    uint32_t SurfaceWidth;
    uint32_t SurfaceHeight;
    uint64_t CurrentSurfaceToken;
    uint64_t CurrentSurfaceDva;
    uint32_t CurrentSurfaceStride;
    uint32_t CurrentSurfaceWidth;
    uint32_t CurrentSurfaceHeight;
    /* Desired A408 backlight state.  Initialization preserves m1n1's
     * historical 99-nit value; setters only mark it dirty, and a successful
     * A408 is the sole operation that clears the dirty bit. */
    uint32_t BrightnessDac;
    BOOLEAN BrightnessUpdatePending;
    uint32_t BootStage;
    volatile LONG Crashed;
    BOOLEAN CpuWasRunning;
    BOOLEAN Initialized;
    BOOLEAN BootAttempted;
    BOOLEAN Booted;
    BOOLEAN IbootAfkInitialized;
    BOOLEAN IbootAfkStarted;
    BOOLEAN IbootInitialized;
    BOOLEAN IbootReady;
    BOOLEAN DcpepAllocated;
    BOOLEAN DcpepReady;
    /* STATUS_SUCCESS only after endpoint 0x37 acknowledged SetShmem with
     * InitComplete.  Optional-path failures are retained even though iBoot
     * takeover continues at 60 Hz. */
    NTSTATUS DcpepInitStatus;
    /* Explicit device-parameter opt-in. Missing/false keeps takeover at the
     * stable fixed 60 Hz milestone even when dcpep is ready. */
    BOOLEAN Fixed120Enabled;
    BOOLEAN Hpd;
    BOOLEAN SurfaceConfigured;
    BOOLEAN PanelPowered;
    BOOLEAN RetirementBarrierReady;
} APPLE_DISPLAY_RTKIT_PLATFORM, *PAPPLE_DISPLAY_RTKIT_PLATFORM;

/* Initializes callbacks and reads CPU state; sends no mailbox traffic. */
NTSTATUS AppleDisplayRtkitPlatformPrepare(
    _Out_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR RegisterBase,
    _In_ SIZE_T RegisterLength,
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Dart);

/* PASSIVE_LEVEL normally, or APC_LEVEL while the caller owns its serialization
 * fast mutex. Performs bounded wake/HELLO/EPMAP, endpoint-0x23 AFK service
 * discovery, HPD polling, mode discovery/selection, SET_MODE, and SET_SURFACE.
 * The caller must quiesce after every failed boot attempt. */
NTSTATUS AppleDisplayRtkitPlatformBoot(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

NTSTATUS AppleDisplayRtkitPlatformConfigureSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height);

/* PASSIVE_LEVEL normally, or APC_LEVEL while the caller owns its serialization
 * fast mutex. Synchronously submits SET_SURFACE for an already paired-DART-
 * mapped linear BGRA surface. Success is command acceptance, not scanout
 * completion. The boot/inherited surface configuration is not changed, so
 * resume and explicit restore remain fail-safe. */
NTSTATUS AppleDisplayRtkitPlatformPublishSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height);

/* v3 dcpep present.  A407 is issued for every call.  The exact transaction is
 * reserved and OutSwapId is written before entering A408, because D589 may be
 * delivered reentrantly from inside that call.  On timeout/parse uncertainty
 * OutSwapId remains valid and both surfaces remain owned until a late exact
 * verdict or AppleDisplayRtkitPlatformQuiesce. */
NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceV3(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint64_t SurfaceToken, _Out_ uint32_t *OutSwapId);

/* PASSIVE_LEVEL normally, or APC_LEVEL under the caller's serialization fast
 * mutex. Brightness is part of A408, so this republishes the currently
 * selected surface rather than inventing a second transport. */
NTSTATUS AppleDisplayRtkitPlatformApplyBrightness(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint32_t BrightnessDac);

VOID AppleDisplayRtkitPlatformSetSwapEventCallback(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_opt_ PAPPLE_DISPLAY_RTKIT_SWAP_EVENT_CALLBACK Callback,
    _In_opt_ PVOID Context);

/*
 * DIRQL-safe mailbox primitives for the ISR. These deliberately bypass the
 * ASC transport: that layer polls, takes callbacks, and assumes it can spin,
 * none of which is legal at DIRQL. They touch only two MMIO registers and no
 * driver state beyond the mapping pointer.
 *
 * Peek reports whether the I2A FIFO has a message. Receive takes exactly one
 * and is only valid immediately after Peek returned TRUE; reading an empty
 * FIFO returns undefined data on this mailbox.
 *
 * These are the ONLY functions in this driver callable above DISPATCH_LEVEL.
 */
BOOLEAN AppleDisplayRtkitPlatformIsrPeek(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

VOID AppleDisplayRtkitPlatformIsrReceive(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _Out_ uint64_t *Payload, _Out_ uint32_t *Endpoint);

/* Lock-free crash flag query for the serialized adapter policy layer. */
BOOLEAN AppleDisplayRtkitPlatformHasCrashed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

/* PASSIVE_LEVEL normally, or APC_LEVEL under the caller's serialization fast
 * mutex; valid after a successful Boot. */
NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ BOOLEAN Power);

/* Restores m1n1's QUIESCED state, releases buffers, leaves ASC running. */
NTSTATUS AppleDisplayRtkitPlatformQuiesce(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

NTSTATUS AppleDisplayRtkitPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

#endif
