/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SDHC_H
#define NTASI_APPLE_SDHC_H

#include <ntddk.h>
#include <wdmguid.h>

#include "AppleSdhcCore.h"
#include "AppleSdhcTelemetry.h"

/*
 * Pin AppleSdhcCore.h's mirrored wdm.h layout against the real headers.  The
 * whole fix is "write two specific bytes"; if any of these ever stops holding
 * the driver must fail to build rather than write two different bytes.
 *
 * NT_PROCESSOR_GROUPS caveat, measured on this build host: the WDK's msbuild
 * targets define NT_PROCESSOR_GROUPS for 64-bit kernel builds, but no header
 * defines it, and none of this repo's macOS cross-build scripts pass it.  It
 * changes the SPELLING of this union and nothing else:
 *
 *   defined       Interrupt { USHORT Level; USHORT Group; ULONG Vector; ... }
 *                 Raw       { USHORT Group;  USHORT MessageCount; ... }
 *   not defined   Interrupt { ULONG  Level;              ULONG Vector; ... }
 *                 Raw       { USHORT Reserved; USHORT MessageCount; ... }
 *
 * Both are 16 bytes with identical member offsets, so the two bytes at union
 * offset 0 are the same two bytes either way -- they are `Raw.Group` to the
 * kernel and the low half of `Interrupt.Level` to a line-based consumer.
 * That is precisely the aliasing sdbus.sys trips over.  The asserts below are
 * therefore written to hold under both spellings, and the one that pins the
 * rewrite target without depending on the macro at all is the MessageCount
 * offset: the field we edit is the two bytes immediately before it.
 */
C_ASSERT(sizeof(CM_PARTIAL_RESOURCE_DESCRIPTOR) ==
         NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR, Type) ==
         NTASI_SDHC_DESCRIPTOR_TYPE_OFFSET);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR, Flags) ==
         NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET);
/* The union alias that is the entire bug: same offset, two meanings. */
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR, u.Interrupt.Level) ==
         NTASI_SDHC_DESCRIPTOR_UNION_OFFSET);
#if defined(NT_PROCESSOR_GROUPS)
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                      u.MessageInterrupt.Raw.Group) ==
         NTASI_SDHC_DESCRIPTOR_UNION_OFFSET);
C_ASSERT(RTL_FIELD_SIZE(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                        u.MessageInterrupt.Raw.Group) == sizeof(USHORT));
#else
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                      u.MessageInterrupt.Raw.Reserved) ==
         NTASI_SDHC_DESCRIPTOR_UNION_OFFSET);
C_ASSERT(RTL_FIELD_SIZE(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                        u.MessageInterrupt.Raw.Reserved) == sizeof(USHORT));
#endif
/* Macro-independent: the rewritten USHORT abuts MessageCount from below. */
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                      u.MessageInterrupt.Raw.MessageCount) ==
         NTASI_SDHC_DESCRIPTOR_UNION_OFFSET + 2);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                      u.MessageInterrupt.Raw.Vector) ==
         NTASI_SDHC_DESCRIPTOR_UNION_OFFSET + 4);
/*
 * The TRANSLATED affinity, which is what stops the 0xA0.  Both spellings of
 * the union put Affinity at union offset 8 and the processor group -- where it
 * exists at all -- at union offset 2, so the two constants below hold with and
 * without NT_PROCESSOR_GROUPS.  KAFFINITY is ULONG_PTR: assert the width too,
 * because narrowing this write to 4 bytes would leave half a mask behind.
 */
C_ASSERT(NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET ==
         NTASI_SDHC_DESCRIPTOR_UNION_OFFSET + 2);
C_ASSERT(NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET ==
         NTASI_SDHC_DESCRIPTOR_UNION_OFFSET + 8);
C_ASSERT(sizeof(KAFFINITY) == NTASI_SDHC_DESCRIPTOR_AFFINITY_SIZE);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR, u.Interrupt.Affinity) ==
         NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET);
C_ASSERT(RTL_FIELD_SIZE(CM_PARTIAL_RESOURCE_DESCRIPTOR, u.Interrupt.Affinity) ==
         NTASI_SDHC_DESCRIPTOR_AFFINITY_SIZE);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                      u.MessageInterrupt.Translated.Affinity) ==
         NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET);
C_ASSERT(RTL_FIELD_SIZE(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                        u.MessageInterrupt.Translated.Affinity) ==
         NTASI_SDHC_DESCRIPTOR_AFFINITY_SIZE);
#if defined(NT_PROCESSOR_GROUPS)
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR,
                      u.MessageInterrupt.Translated.Group) ==
         NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_DESCRIPTOR, u.Interrupt.Group) ==
         NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET);
#endif
C_ASSERT(FIELD_OFFSET(CM_RESOURCE_LIST, Count) ==
         NTASI_SDHC_RESOURCE_LIST_COUNT_OFFSET);
C_ASSERT(FIELD_OFFSET(CM_RESOURCE_LIST, List) ==
         NTASI_SDHC_RESOURCE_LIST_FIRST_FULL_OFFSET);
C_ASSERT(FIELD_OFFSET(CM_FULL_RESOURCE_DESCRIPTOR, PartialResourceList) ==
         NTASI_SDHC_FULL_PARTIAL_LIST_OFFSET);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_LIST, Count) ==
         NTASI_SDHC_PARTIAL_LIST_COUNT_OFFSET);
C_ASSERT(FIELD_OFFSET(CM_PARTIAL_RESOURCE_LIST, PartialDescriptors) ==
         NTASI_SDHC_PARTIAL_LIST_FIRST_OFFSET);
C_ASSERT(CmResourceTypeInterrupt == (int)NTASI_SDHC_RESOURCE_TYPE_INTERRUPT);
C_ASSERT(CM_RESOURCE_INTERRUPT_MESSAGE == NTASI_SDHC_INTERRUPT_MESSAGE);

/* Pool tag, read as "SdhF" in a pool dump. */
#define APPLE_SDHC_POOL_TAG 'FhdS'

/*
 * The only device this filter may ever attach to.  Matched as a
 * case-insensitive prefix of any published hardware ID, so the longer forms
 * PnP also publishes (&SUBSYS_975517A0&REV_01, &CC_080501, ...) all hit.
 *
 * The INF already binds nothing else, so this is belt and braces: it is what
 * makes it impossible for the filter to end up in an unrelated stack even if
 * the service name is ever reached through a class-wide UpperFilters entry.
 */
#define APPLE_SDHC_HARDWARE_ID_PREFIX L"PCI\\VEN_17A0&DEV_9755"

/*
 * Registry knobs, all on the driver software key and all read once at
 * AddDevice.  They exist so a hypothesis can be tested with reg.exe plus
 * `pnputil /restart-device` instead of a rebuild, a re-sign, a re-stage and a
 * boot -- which is the difference between minutes and hours on this project.
 * Every one of them is reported back in the telemetry record's policy_flags,
 * so a capture always says which behaviour produced it.
 */
#define APPLE_SDHC_VALUE_PIN_AFFINITY L"NtasiSdhcPinTranslatedAffinity"
#define APPLE_SDHC_VALUE_INVERT_CD L"NtasiSdhcInvertCardDetect"
#define APPLE_SDHC_VALUE_REWRITE_GROUP L"NtasiSdhcRewriteRawGroup"
#define APPLE_SDHC_VALUE_SAMPLE_MMIO L"NtasiSdhcSampleAperture"
/*
 * Permit that sample on the path this devnode actually takes -- the one where
 * sdbus FAILED IRP_MN_START_DEVICE.  Requires the two values above and a fresh
 * NTASI_SDHC_LIVENESS_OK; see APPLE_SDHC_POLICY_SAMPLE_MMIO_ON_FAILED_START.
 */
#define APPLE_SDHC_VALUE_SAMPLE_MMIO_FAILED_START \
    L"NtasiSdhcSampleApertureOnFailedStart"
/*
 * The master switch for every PCI configuration access, and separately for the
 * one that reaches EXTENDED config space.  Both default to 0.  Nothing
 * downstream -- the aperture sample, the PECONF repair -- can run without the
 * first, because the liveness ladder that authorises them is itself a config
 * read.  See AppleSdhcTelemetry.h and the boot failure in AppleSdhc.c's header.
 */
#define APPLE_SDHC_VALUE_PROBE_CONFIG L"NtasiSdhcProbeConfigSpace"
#define APPLE_SDHC_VALUE_PROBE_EXTENDED L"NtasiSdhcProbeExtendedConfig"

typedef struct _APPLE_SDHC_FILTER_EXTENSION {
    /* Our own filter DO, for symmetry with the two below. */
    PDEVICE_OBJECT Self;
    /* What IoAttachDeviceToDeviceStack returned: sdbus.sys' FDO. */
    PDEVICE_OBJECT LowerDeviceObject;
    /* The PDO pci.sys created at 02:00.0. */
    PDEVICE_OBJECT PhysicalDeviceObject;
    IO_REMOVE_LOCK RemoveLock;

    /*
     * START-path state.  Only ever written by the IRP_MN_START_DEVICE
     * dispatch, which the PnP manager serialises per devnode, and only ever
     * read by the same invocation -- the IRP is forwarded synchronously.
     */
    PCM_RESOURCE_LIST RewrittenList;
    struct ntasi_sdhc_rewrite_plan Plan;
    /*
     * The TRANSLATED list, narrowed to one processor for the same window.
     * Held separately because it is a different buffer with a different
     * pointer: Parameters.StartDevice.AllocatedResourcesTranslated.
     */
    PCM_RESOURCE_LIST PinnedList;
    struct ntasi_sdhc_affinity_plan AffinityPlan;
    NTSTATUS LowerStartStatus;
    ULONG StartCount;

    /*
     * BUS_INTERFACE_STANDARD, taken from the PDO at AddDevice and dereferenced
     * at REMOVE.  This is the same config-space path sdbus itself uses for the
     * Slot Information Register at 0x40, and it is what lets this filter both
     * READ the GL9755's PECONF and, when explicitly enabled, repair its
     * INVERT_CD/INVERT_WP bits.
     */
    BUS_INTERFACE_STANDARD BusInterface;
    BOOLEAN BusInterfaceValid;

    /* The one record an operator reads back.  Kept live in the extension so
     * every publish is a full snapshot rather than a delta. */
    struct apple_sdhc_start_telemetry_v1 Telemetry;
} APPLE_SDHC_FILTER_EXTENSION, *PAPPLE_SDHC_FILTER_EXTENSION;

DRIVER_INITIALIZE DriverEntry;
DRIVER_ADD_DEVICE AppleSdhcAddDevice;
DRIVER_UNLOAD AppleSdhcUnload;
DRIVER_DISPATCH AppleSdhcDispatchPassThrough;
DRIVER_DISPATCH AppleSdhcDispatchPower;
DRIVER_DISPATCH AppleSdhcDispatchPnp;
IO_COMPLETION_ROUTINE AppleSdhcSignalCompletion;

#endif
