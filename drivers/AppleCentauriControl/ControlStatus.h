/* SPDX-License-Identifier: MIT */
#pragma once
#define CEN_CONTROL_STATUS_VERSION 12u
#define IOCTL_CEN_CONTROL_EXPOSE_RADIOS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x807, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_CEN_CONTROL_STATUS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_CEN_CONTROL_DMA_PROBE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_CEN_CONTROL_RESET_REQUEST CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_CEN_CONTROL_RESET_ARM CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_CEN_CONTROL_ROM_BOOT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define IOCTL_CEN_CONTROL_RUNTIME_BOOT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_WRITE_ACCESS)
typedef struct _CEN_RADIO_STATUS {
    ULONG Identity, Ready, Messages, Interrupts;
    ULONG ExecutionStage, IpcState;
    ULONGLONG CpuBar, BarLength;
} CEN_RADIO_STATUS;
typedef struct _CEN_CONTROL_STATUS {
    ULONG Size, Version, Phase, LastStatus;
    ULONG PciIdentity, PciCommand, Bar0, MemoryResources;
    ULONGLONG CpuBar0, Bar0Length;
    ULONG ExecutionStage, ImageResponse, InterruptResources, Reserved;
    ULONG Vector[4], MessageNumber[4], MessageSignaled[4];
    LONG InterruptCount[4];
    ULONG DmaStatus, DmaProbeCount, DmaReusePassed, DmaReserved;
    ULONGLONG DmaAddress[3], DmaIpa[3], DmaLength[3];
    ULONG DmaBatches, DmaMaps, DmaUnmaps, DmaAllocations, DmaLive, DmaPoisoned;
    LONG DmaBatchStatus;
    ULONG DmaBatchDone, DmaBatchCount;
    ULONG RomStatus, RomAttempted, RomPublished, RomStage, RomResponse, RomWaits, RomWakes, RomReserved;
    ULONGLONG RomImageBytes, RomImageDma, RomDescriptorDma, RomElapsed100ns;
    ULONG ResetArmStatus, ResetArmReserved;
    ULONGLONG ResetBackend[4], ResetCleanup;
    ULONG ResetRequestState, ResetRequestStatus;
    ULONG OwnerBindCount, OwnerReserved;
    ULONG ResetQueryStatus, ResetSupportedTypes;
    ULONG ResetValidationStatus, ResetSize, ResetVersion, ResetCallbacks;
    ULONGLONG RomImageIpa, RomDescriptorIpa;
    ULONG RomTraceCount, RomTrace[16][3];
    CEN_RADIO_STATUS Radio[2];
    ULONG RuntimeStatus, RuntimePhase, RuntimeAttempted, RuntimePublished;
    ULONG RuntimeStage, RuntimeIpc, RuntimeWaits, RuntimeWakes;
    ULONGLONG RuntimeElapsed100ns, SecondaryDma, SecondaryBytes, ContextDma;
    ULONG CchiMainHead, CchiTail, AlphaStage, BetaStage, WorkingBytes[3];
    ULONGLONG WorkingDma[3];
    ULONG ExposeStatus, ExposedRadios;
} CEN_CONTROL_STATUS;

/* Only the pinned firmware-owned crash extent is described, never arbitrary memory. */
#define IOCTL_CEN_CONTROL_CRASH_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x808, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _CEN_CRASH_INFO {
    ULONG Size, Version, SecondaryBytes, Offset, Length, Reserved;
    ULONGLONG SecondaryIpa;
} CEN_CRASH_INFO;
