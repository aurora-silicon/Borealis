/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct _CEN_BT_REPORT_COUNTS {
    uint32_t Reports,PhyFixed,ScanResponseFixed,Truncated;
} CEN_BT_REPORT_COUNTS;
/* Caller-owned HCI event copy only; never device-visible DMA storage. */
CEN_BT_REPORT_COUNTS CenBtNormalizeScanReports(uint8_t *Data,size_t Length);
