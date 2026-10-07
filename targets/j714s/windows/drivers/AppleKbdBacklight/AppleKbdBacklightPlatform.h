/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#pragma once
#include <stdint.h>

/* Hardware data only; the PWM arithmetic and Windows interface are shared. */
typedef struct _APPLE_KBL_PLATFORM {
    uint64_t PwmBase, PmgrBase;
    uint32_t PwmSize, PmgrSize;
    uint32_t FabricOffset, SioOffset, FpwmOffset;
    uint32_t ClockHz, PeriodNs;
} APPLE_KBL_PLATFORM;

static const APPLE_KBL_PLATFORM AppleKblPlatforms[] = {
    {UINT64_C(0x39b030000), UINT64_C(0x290280000), 0x4000, 0x1000,
     UINT32_MAX, 0x1c0, 0x1e8, 24000000, 40000},
    /* T6050 J714s: exact x1n1 PWM/PMGR aliases, validated against live ADT
     * before firmware publishes NTAS3051. Critical parents are never gated. */
    {UINT64_C(0x62610000), UINT64_C(0x62614000), 0x4000, 0x4000,
     0x288, 0x290, 0x2a8, 24000000, 40000},
};
