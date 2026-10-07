/* SPDX-License-Identifier: MIT */
#pragma once
#include "CentauriOwner.h"
#include "../AppleCentauriCommon/CentauriNative.h"
NTSTATUS CenTransportCreate(WDFDEVICE Device,CEN_RADIO_FUNCTION *Radio,CEN_OWNER_LINK *Owner);
NTSTATUS CenTransportExpose(WDFDEVICE Device);
VOID CenTransportInterrupt(WDFDEVICE Device,ULONG Messages);
BOOLEAN CenTransportHasLease(WDFDEVICE Device);
VOID CenTransportOffline(WDFDEVICE Device);
