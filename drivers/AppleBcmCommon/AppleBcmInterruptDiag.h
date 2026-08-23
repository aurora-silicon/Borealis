/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_INTERRUPT_DIAG_H
#define APPLE_BCM_INTERRUPT_DIAG_H

/*
 * ===========================================================================
 * The five gates between "this driver wants a message interrupt" and
 * "a message interrupt arrived", each reported independently, in one boot
 * ===========================================================================
 *
 * Every previous attempt to explain why no interrupt ever arrives on this
 * machine collapsed several independent questions into one unfalsifiable
 * claim ("MSI is not delivering"). There are actually five gates in series,
 * and every one of them fails silently:
 *
 *   Gate 1  DEVNODE POLICY. Did the INF's [Device_InterruptPolicy] AddReg
 *           actually land on THIS devnode? An INF can install perfectly while
 *           a different section matched, in which case MSISupported is simply
 *           absent and pci.sys falls back to its default. Read from the live
 *           hardware key, never assumed from the INF text.
 *           -> AppleBcmInterruptDiagReadPolicy
 *
 *   Gate 2  RESOURCE ASSIGNMENT. Did PnP hand this device an interrupt
 *           resource at all, and does that resource carry
 *           CM_RESOURCE_INTERRUPT_MESSAGE? A line-based resource here means
 *           pci.sys never requested a message.
 *           -> AppleBcmInterruptDiagDescribeResources
 *
 *   Gate 3  CONNECT. Did the connect actually stay message-based?
 *           IoConnectInterruptEx silently degrades to a LINE interrupt
 *           whenever IopConnectMessageBasedInterrupt fails AND the caller
 *           supplied a FallBackServiceRoutine -- and for a KMDF driver the
 *           caller is KMDF, which always supplies one. The only in-band trace
 *           is the rewritten params->Version, which a KMDF client never sees.
 *           WDF_INTERRUPT_INFO.MessageSignaled, read AFTER the framework has
 *           connected, is the observable that survives that degradation.
 *           -> AppleBcmInterruptDiagDescribeConnected
 *
 *   Gate 4  ARMING. Is the endpoint's own MSI capability enabled, and pointed
 *           at the IOVA the DART maps the AIC doorbell at? This is the one
 *           observable that cannot lie about whether a request ever happened,
 *           because pci.sys and nothing else owns that capability.
 *           -> AppleBcmInterruptDiagReportMsi (see AppleBcmMsiDiag.h)
 *
 *   Gate 5  DELIVERY. Did an ISR actually run? Only the driver's own counter
 *           answers that, and only after the datapath has been started with
 *           the interrupt already connected.
 *           -> each driver's own InterruptCount, logged at stop.
 *
 * ===========================================================================
 * WHEN gates 3-5 can be evaluated at all
 * ===========================================================================
 *
 * KMDF connects a device's interrupts AFTER EvtDevicePrepareHardware and
 * AFTER EvtDeviceD0Entry, immediately before EvtDeviceD0EntryPostInterruptsEnabled:
 *
 *     EvtDevicePrepareHardware
 *     EvtDeviceD0Entry
 *     <framework calls IoConnectInterruptEx for every WDFINTERRUPT>
 *     EvtInterruptEnable
 *     EvtDeviceD0EntryPostInterruptsEnabled
 *     EvtDeviceSelfManagedIoInit
 *
 * That ordering is the reason both radios must do their interrupt-dependent
 * bring-up from EvtDeviceD0EntryPostInterruptsEnabled and not, as they
 * previously did, from EvtDevicePrepareHardware. Work done in
 * PrepareHardware runs with the interrupt provably not connected, so it can
 * only ever complete by polling -- and a polled completion in that window
 * says nothing whatsoever about whether MSI works. Gate 5 measured there is
 * not evidence; it is a tautology.
 */

#include <ntddk.h>
#include <wdf.h>

#include "AppleBcmMsiDiag.h"

/* Reads one dword of this function's PCI configuration space. Each driver
 * already has exactly this, wrapped around BUS_INTERFACE_STANDARD.GetBusData. */
typedef NTSTATUS (*APPLE_BCM_CONFIG_READ32)(PVOID Context, ULONG Offset,
                                            PULONG Value);

typedef struct _APPLE_BCM_INTERRUPT_FACTS {
    /* Gate 1 */
    BOOLEAN PolicyKeyPresent;
    BOOLEAN PolicyMsiSupportedPresent;
    ULONG PolicyMsiSupported;
    BOOLEAN PolicyMessageLimitPresent;
    ULONG PolicyMessageLimit;

    /* Gate 2 */
    ULONG ResourceCount;
    ULONG InterruptResourceCount;
    BOOLEAN ResourceAssigned;
    BOOLEAN ResourceMessageSignaled;
    ULONG ResourceMessageCount; /* from the RAW descriptor */
    ULONG ResourceVector;       /* from the TRANSLATED descriptor */
    ULONG ResourceLevel;
    ULONG ResourceFlags;

    /* Gate 3 */
    BOOLEAN ConnectedInfoValid;
    BOOLEAN ConnectedMessageSignaled;
    ULONG ConnectedMessageNumber;
    ULONG ConnectedVector;
    ULONG ConnectedIrql;

    /* Gate 4 */
    BOOLEAN MsiReportValid;
    struct apple_bcm_msi_report MsiReport;
} APPLE_BCM_INTERRUPT_FACTS, *PAPPLE_BCM_INTERRUPT_FACTS;

/*
 * Gate 1. Reads the device's own hardware key -- the same key the INF's
 * [<Install>.NT.HW] AddReg writes -- so "the INF says MSISupported=1" is
 * replaced by "this devnode has MSISupported=<value>". Absence is reported as
 * absence, never defaulted.
 */
VOID AppleBcmInterruptDiagReadPolicy(WDFDEVICE Device, PCSTR Prefix,
                                     PAPPLE_BCM_INTERRUPT_FACTS Facts);

/*
 * Gate 2. Logs every resource in both lists and records the interrupt facts.
 * More than one interrupt resource is recorded rather than rejected here; the
 * caller decides what its own contract is.
 */
VOID AppleBcmInterruptDiagDescribeResources(WDFCMRESLIST ResourcesRaw,
                                            WDFCMRESLIST ResourcesTranslated,
                                            PCSTR Prefix,
                                            PAPPLE_BCM_INTERRUPT_FACTS Facts);

/*
 * Gate 3. MUST be called after the framework has connected the interrupt, i.e.
 * from EvtDeviceD0EntryPostInterruptsEnabled or later. Calling it earlier
 * reports the resource's intent rather than the connect's outcome, which is
 * exactly the confusion this whole file exists to remove -- so it refuses to
 * record anything when Interrupt is NULL.
 */
VOID AppleBcmInterruptDiagDescribeConnected(WDFINTERRUPT Interrupt,
                                            PCSTR Prefix,
                                            PAPPLE_BCM_INTERRUPT_FACTS Facts);

/*
 * Gate 4. Reads 256 bytes of configuration space and parses the MSI
 * capability. ExpectedDoorbellIova should be the msi_doorbell_iova the DART
 * provider reported for this boot (0 if no provider answered), so the
 * comparison is against a live value rather than a compiled-in constant.
 */
NTSTATUS AppleBcmInterruptDiagReportMsi(APPLE_BCM_CONFIG_READ32 Read,
                                        PVOID ReadContext,
                                        ULONGLONG ExpectedDoorbellIova,
                                        PCSTR Prefix,
                                        PAPPLE_BCM_INTERRUPT_FACTS Facts);

/*
 * One summary block naming which gate failed first and what to do about it.
 * Emitted at DPFLTR_ERROR_LEVEL when any gate is closed so it survives a
 * default-filtered serial log, and at INFO level when all four are open.
 */
VOID AppleBcmInterruptDiagSummarize(const APPLE_BCM_INTERRUPT_FACTS *Facts,
                                    LONG InterruptsObserved, PCSTR Prefix);

#endif
