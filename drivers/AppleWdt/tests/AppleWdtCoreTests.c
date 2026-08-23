/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleWdtCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-wdt: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_register_offsets(void)
{
    /* Literal offsets from repos/m1n1/src/wdt.c. */
    check(APPLE_WDT_REG_COUNT == 0x10u, "WDT_COUNT offset");
    check(APPLE_WDT_REG_ALARM == 0x14u, "WDT_ALARM offset");
    check(APPLE_WDT_REG_CTL == 0x1cu, "WDT_CTL offset");
}

static void test_ctl_disable_value(void)
{
    /* wdt_disable(): write32(wdt_base + WDT_CTL, 0). */
    check(APPLE_WDT_CTL_DISABLE == 0x0u, "CTL disable literal");
    check(apple_wdt_ctl_disable_value() == 0x0u, "ctl_disable_value()");
}

static void test_ctl_enable_value(void)
{
    /* wdt_reboot(): write32(wdt_base + WDT_CTL, 4). */
    check(APPLE_WDT_CTL_ENABLE == 0x4u, "CTL enable literal");
    check(APPLE_WDT_CTL_ENABLE == (1u << 2), "CTL enable is bit 2");
    check(apple_wdt_ctl_enable_value() == 0x4u, "ctl_enable_value()");
}

static void test_is_enabled_predicate(void)
{
    check(!apple_wdt_ctl_is_enabled(0x0u), "0 -> disabled");
    check(apple_wdt_ctl_is_enabled(0x4u), "4 -> enabled");
    /* Enable bit set alongside unrelated bits still reads as enabled. */
    check(apple_wdt_ctl_is_enabled(0xfffffffcu | APPLE_WDT_CTL_ENABLE),
          "enable bit set among other bits -> enabled");
    /* Unrelated bits set, enable bit clear, must not read as enabled. */
    check(!apple_wdt_ctl_is_enabled(0xfffffffbu), "enable bit clear -> disabled");
}

static void test_has_secondary(void)
{
    /* wdt.c: if (wdt_version == 2 || wdt_version == 3) */
    check(!apple_wdt_has_secondary(0u), "version 0 -> no secondary");
    check(!apple_wdt_has_secondary(1u), "version 1 -> no secondary");
    check(apple_wdt_has_secondary(2u), "version 2 -> secondary");
    check(apple_wdt_has_secondary(3u), "version 3 -> secondary");
    check(!apple_wdt_has_secondary(4u), "version 4 -> no secondary");
    check(!apple_wdt_has_secondary(0xffffffffu), "bogus version -> no secondary");
}

static void test_reboot_program(void)
{
    /* wdt_reboot()'s own call: ALARM=0x100000, COUNT=0, CTL=4. */
    struct apple_wdt_reboot_program p =
        apple_wdt_reboot_program(APPLE_WDT_REBOOT_ALARM_TICKS);
    check(p.alarm == 0x100000u, "reboot program alarm == 0x100000");
    check(p.count == 0x0u, "reboot program count == 0");
    check(p.ctl == 0x4u, "reboot program ctl == 4");

    /* alarm_ticks is a pass-through parameter (wdt.c hardcodes it, but the
     * write sequence/other two values do not depend on its magnitude). */
    struct apple_wdt_reboot_program q = apple_wdt_reboot_program(0x1000u);
    check(q.alarm == 0x1000u, "custom alarm ticks preserved");
    check(q.count == 0x0u, "custom program count == 0");
    check(q.ctl == APPLE_WDT_CTL_ENABLE, "custom program ctl == enable value");

    struct apple_wdt_reboot_program z = apple_wdt_reboot_program(0x0u);
    check(z.alarm == 0x0u, "zero alarm ticks preserved");
    check(z.ctl == 0x4u, "zero-alarm program still arms (ctl == 4)");
}

int main(void)
{
    test_register_offsets();
    test_ctl_disable_value();
    test_ctl_enable_value();
    test_is_enabled_predicate();
    test_has_secondary();
    test_reboot_program();
    printf("apple-wdt: register/control contract passed\n");
    return 0;
}
