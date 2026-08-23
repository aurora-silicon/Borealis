/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "AppleWdtCore.h"

/* Pin the register offsets and control values against the literals in
 * repos/m1n1/src/wdt.c (WDT_COUNT/WDT_ALARM/WDT_CTL and the 0/4 writes). */
_Static_assert(APPLE_WDT_REG_COUNT == 0x10u, "wdt.c WDT_COUNT");
_Static_assert(APPLE_WDT_REG_ALARM == 0x14u, "wdt.c WDT_ALARM");
_Static_assert(APPLE_WDT_REG_CTL == 0x1cu, "wdt.c WDT_CTL");
_Static_assert(APPLE_WDT_CTL_DISABLE == 0x0u, "wdt_disable() writes CTL=0");
_Static_assert(APPLE_WDT_CTL_ENABLE == 0x4u, "wdt_reboot() writes CTL=4");
_Static_assert(APPLE_WDT_REBOOT_ALARM_TICKS == 0x100000u,
               "wdt_reboot() writes ALARM=0x100000");
_Static_assert(APPLE_WDT_REBOOT_COUNT_RESET == 0x0u,
               "wdt_reboot() writes COUNT=0");

uint32_t apple_wdt_ctl_disable_value(void)
{
    return APPLE_WDT_CTL_DISABLE;
}

uint32_t apple_wdt_ctl_enable_value(void)
{
    return APPLE_WDT_CTL_ENABLE;
}

bool apple_wdt_ctl_is_enabled(uint32_t ctl)
{
    return (ctl & APPLE_WDT_CTL_ENABLE) != 0u;
}

bool apple_wdt_has_secondary(uint32_t wdt_version)
{
    return wdt_version == 2u || wdt_version == 3u;
}

struct apple_wdt_reboot_program apple_wdt_reboot_program(uint32_t alarm_ticks)
{
    struct apple_wdt_reboot_program program;

    program.alarm = alarm_ticks;
    program.count = APPLE_WDT_REBOOT_COUNT_RESET;
    program.ctl = APPLE_WDT_CTL_ENABLE;

    return program;
}
