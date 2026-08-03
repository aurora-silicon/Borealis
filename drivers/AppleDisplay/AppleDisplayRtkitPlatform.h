/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_RTKIT_PLATFORM_H
#define ASI_APPLE_DISPLAY_RTKIT_PLATFORM_H

#include <ntddk.h>

#include "AppleDisplayDartPlatform.h"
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
    uint32_t SwapId;
    uint32_t TimingCount;
    uint32_t ColorCount;
    uint64_t SurfaceDva;
    uint32_t SurfaceStride;
    uint32_t SurfaceWidth;
    uint32_t SurfaceHeight;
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
    BOOLEAN Hpd;
    BOOLEAN SurfaceConfigured;
    BOOLEAN PanelPowered;
} APPLE_DISPLAY_RTKIT_PLATFORM, *PAPPLE_DISPLAY_RTKIT_PLATFORM;

/* Initializes callbacks and reads CPU state; sends no mailbox traffic. */
NTSTATUS AppleDisplayRtkitPlatformPrepare(
    _Out_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_reads_bytes_(RegisterLength) PUCHAR RegisterBase,
    _In_ SIZE_T RegisterLength,
    _Inout_ PAPPLE_DISPLAY_DART_PLATFORM Dart);

/* PASSIVE_LEVEL only. Performs bounded wake/HELLO/EPMAP, endpoint-0x23 AFK
 * service discovery, HPD polling, mode discovery/selection, SET_MODE, and
 * SET_SURFACE. The caller must quiesce after every failed boot attempt. */
NTSTATUS AppleDisplayRtkitPlatformBoot(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

NTSTATUS AppleDisplayRtkitPlatformConfigureSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height);

/* PASSIVE_LEVEL only. Synchronously submits SET_SURFACE for an already
 * paired-DART-mapped linear BGRA surface. Success is command acceptance,
 * not scanout completion. The boot/inherited surface configuration is not
 * changed, so resume and explicit restore remain fail-safe. */
NTSTATUS AppleDisplayRtkitPlatformPublishSurface(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ uint64_t DeviceAddress, _In_ uint32_t Stride,
    _In_ uint32_t Width, _In_ uint32_t Height);

/* Lock-free crash flag query for the serialized adapter policy layer. */
BOOLEAN AppleDisplayRtkitPlatformHasCrashed(
    _In_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

/* PASSIVE_LEVEL only; valid after a successful Boot. */
NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,
    _In_ BOOLEAN Power);

/* Restores m1n1's QUIESCED state, releases buffers, leaves ASC running. */
NTSTATUS AppleDisplayRtkitPlatformQuiesce(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

NTSTATUS AppleDisplayRtkitPlatformRelease(
    _Inout_ PAPPLE_DISPLAY_RTKIT_PLATFORM Platform);

#endif
