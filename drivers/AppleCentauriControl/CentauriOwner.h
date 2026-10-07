/* SPDX-License-Identifier: MIT */
#pragma once
#include "CentauriRom.h"
#include "CentauriRadio.h"
#include "CentauriRuntime.h"
#include "ControlStatus.h"
/* Internal, versioned interface: the ACPI platform device outlives PCI
 * personality replacement. It owns all firmware DMA; PCI Control owns BARs
 * and interrupts. One Control lease at a time, with no copying of DMA tokens. */
typedef struct _CEN_BOOT_OWNER {
    CEN_DART *Dart;
    CEN_ROM Rom;
    CEN_RUNTIME Runtime;
    ULONG BindCount;
    CEN_RADIO_FUNCTION *Radio[2];
    KEVENT RadioEvent;
    volatile LONG ResetRequestState; /* 0 absent, 1 queued/running, 2 returned */
    NTSTATUS ResetRequestStatus;
} CEN_BOOT_OWNER;
typedef struct _CEN_OWNER_INTERFACE {
    INTERFACE Header;
    NTSTATUS (*Acquire)(PVOID Context, CEN_BOOT_OWNER **Boot);
    VOID (*Release)(PVOID Context, CEN_BOOT_OWNER *Boot);
    NTSTATUS (*RequestReset)(PVOID Context, CEN_BOOT_OWNER *Boot,
        const DEVICE_RESET_INTERFACE_STANDARD *Reset);
    NTSTATUS (*RegisterRadio)(PVOID Context, CEN_RADIO_FUNCTION *Radio);
    VOID (*UnregisterRadio)(PVOID Context, CEN_RADIO_FUNCTION *Radio);
    VOID (*RadioReady)(PVOID Context, CEN_RADIO_FUNCTION *Radio, BOOLEAN Ready);
    VOID (*RadioSnapshot)(PVOID Context, CEN_RADIO_STATUS Status[2]);
    NTSTATUS (*LockRuntime)(PVOID Context, CEN_BOOT_OWNER *Boot);
    VOID (*UnlockRuntime)(PVOID Context);
    NTSTATUS (*ExposeRadios)(PVOID Context,CEN_BOOT_OWNER *Boot,ULONG *Mask);
} CEN_OWNER_INTERFACE;
typedef struct _CEN_OWNER_LINK {
    WDFIOTARGET Target;
    CEN_OWNER_INTERFACE Interface;
    BOOLEAN Held;
    CEN_BOOT_OWNER *Boot;
} CEN_OWNER_LINK;
BOOLEAN CenOwnerIsPlatform(PWDFDEVICE_INIT Init);
NTSTATUS CenOwnerAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init);
NTSTATUS CenOwnerBind(WDFDEVICE Device, CEN_OWNER_LINK *Link);
VOID CenOwnerUnbind(CEN_OWNER_LINK *Link);
NTSTATUS CenOwnerConnect(WDFDEVICE Device, CEN_OWNER_LINK *Link);
