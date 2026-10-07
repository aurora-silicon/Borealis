/* SPDX-License-Identifier: MIT */
#pragma once
#include "CentauriDma.h"
/* Native PCI function resources owned by the shared platform core. Radio
 * frontends will consume leases; they do not own firmware or PCI reset. */
typedef struct _CEN_RADIO_FUNCTION {
    WDFDEVICE Device;
    BUS_INTERFACE_STANDARD Bus;
    PUCHAR Bar;
    SIZE_T BarLength;
    UINT64 CpuBar;
    ULONG Role, Identity, Messages;
    volatile LONG Ready, Interrupts;
    PKEVENT BootEvent;
    struct _CEN_BOOT_OWNER *Boot;
} CEN_RADIO_FUNCTION;
ULONG CenRadioRole(PWDFDEVICE_INIT Init);
NTSTATUS CenRadioAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init, ULONG Role);
