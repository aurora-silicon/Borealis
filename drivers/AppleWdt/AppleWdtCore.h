/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_WDT_CORE_H
#define NTASI_APPLE_WDT_CORE_H

/*
 * Apple WDT (watchdog timer) register/control contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/wdt.c + wdt.h).
 * wdt.c is small (58 lines) and is reproduced here in full for provenance:
 *
 *   #define WDT_COUNT 0x10
 *   #define WDT_ALARM 0x14
 *   #define WDT_CTL   0x1c
 *
 *   void wdt_disable(void)
 *   {
 *       ...
 *       write32(wdt_base + WDT_CTL, 0);
 *       ...
 *       // disable secondary watchdog if wdt-version is 2 or 3
 *       if (wdt_version == 2 || wdt_version == 3) {
 *           ...
 *           write32(wdt_2nd, 0);   // NB: reg[2] from the ADT already *is* the
 *                                  // secondary WDT's control register address
 *                                  // (no + WDT_CTL offset is added), unlike
 *                                  // the primary WDT below.
 *       }
 *   }
 *
 *   void wdt_reboot(void)
 *   {
 *       ...
 *       write32(wdt_base + WDT_ALARM, 0x100000);
 *       write32(wdt_base + WDT_COUNT, 0);
 *       write32(wdt_base + WDT_CTL, 4);
 *   }
 *
 * This seam models exactly what wdt.c does and nothing more:
 *   - the three register offsets (COUNT, ALARM, CTL), relative to the WDT
 *     base address;
 *   - the two control-register values wdt.c ever writes: 0 (disable) and
 *     4 (enable/arm, used only by wdt_reboot() to force a watchdog reset);
 *     bit 2 (0x4) is therefore modeled as the enable bit;
 *   - the wdt-version check (`== 2 || == 3`) that gates whether a secondary
 *     watchdog exists;
 *   - the exact 3-register write sequence + values of wdt_reboot(), with the
 *     alarm tick count parameterized (m1n1 always calls it with 0x100000,
 *     hardcoded, not computed from a clock rate or millisecond value).
 *
 * wdt.c does NOT compute a timeout from a tick rate / clock frequency: the
 * 0x100000 alarm value in wdt_reboot() is a bare literal, not
 * `mrs(CNTFRQ_EL0) * seconds` or similar. (m1n1's *separate* hv_wdt.c module
 * does use CNTFRQ_EL0-based tick math, but that is a software heartbeat
 * watchdog for the hypervisor debug monitor -- a different mechanism that
 * does not touch these WDT_COUNT/WDT_ALARM/WDT_CTL hardware registers at
 * all. It is out of scope for this seam.) Per the porting instructions, we
 * do not invent timeout-from-clock arithmetic that wdt.c itself doesn't do.
 *
 * The WDT base address (and, per wdt-version, a second base address for a
 * secondary watchdog) comes from the ADT `/arm-io/wdt` node's `reg` property
 * and `wdt-version` property. No address is hard-coded here; the ADT is the
 * sole source of truth for it, exactly as in wdt.c's adt_get_reg() calls.
 *
 * Pure C, no MMIO/UEFI/WDK dependencies.
 */

#include <stdbool.h>
#include <stdint.h>

/* Register offsets from the WDT base address (wdt.c). */
#define APPLE_WDT_REG_COUNT 0x10u /* down/up counter */
#define APPLE_WDT_REG_ALARM 0x14u /* compare/timeout value */
#define APPLE_WDT_REG_CTL   0x1cu /* control register */

/*
 * Control-register (WDT_CTL) bit wdt.c treats as "enabled": wdt_reboot()
 * writes CTL = 4 to arm the watchdog after programming ALARM/COUNT.
 */
#define APPLE_WDT_CTL_ENABLE (1u << 2) /* == 0x4 */

/* The literal control value wdt_disable() writes to turn the watchdog off. */
#define APPLE_WDT_CTL_DISABLE 0x0u

/*
 * wdt_reboot()'s hardcoded alarm tick count and the count-register reset
 * value it writes before arming. Not derived from any clock/ms formula.
 */
#define APPLE_WDT_REBOOT_ALARM_TICKS 0x100000u
#define APPLE_WDT_REBOOT_COUNT_RESET 0x0u

/* The exact register/value triple wdt_reboot() writes (ALARM, then COUNT,
 * then CTL, in that order). */
struct apple_wdt_reboot_program {
    uint32_t alarm;
    uint32_t count;
    uint32_t ctl;
};

/* The CTL value wdt_disable() writes to the primary (and, when present, the
 * secondary) watchdog: always 0. */
uint32_t apple_wdt_ctl_disable_value(void);

/* The CTL value wdt_reboot() writes to arm/enable the watchdog: always
 * APPLE_WDT_CTL_ENABLE (0x4). This is "the value to configure a timeout" --
 * paired with the ALARM/COUNT program below, it starts the countdown. */
uint32_t apple_wdt_ctl_enable_value(void);

/* Is the enable bit set in a CTL register snapshot? */
bool apple_wdt_ctl_is_enabled(uint32_t ctl);

/*
 * wdt.c's secondary-watchdog gate: `wdt_version == 2 || wdt_version == 3`.
 * wdt_disable() reads this ADT property and only touches a second WDT
 * register (reg[2]) when it holds.
 */
bool apple_wdt_has_secondary(uint32_t wdt_version);

/*
 * Build the register program wdt_reboot() writes to force a watchdog reset
 * after `alarm_ticks` ticks: ALARM = alarm_ticks, COUNT = 0,
 * CTL = APPLE_WDT_CTL_ENABLE. Pass APPLE_WDT_REBOOT_ALARM_TICKS to reproduce
 * wdt_reboot()'s own call exactly.
 */
struct apple_wdt_reboot_program apple_wdt_reboot_program(uint32_t alarm_ticks);

#endif
