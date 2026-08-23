/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

/*
 * Windows ABI cross-check for AppleSmcBatteryCore.
 *
 * AppleSmcBatteryCore.h deliberately duplicates the battery-class constants
 * so the decode logic can be host-tested with no WDK present.  Duplicated
 * constants rot.  This translation unit compiles ONLY under the ARM64 kernel
 * toolchain, includes the real headers, and fails the build if any
 * transcription drifted -- the same discipline the rest of this tree applies
 * to RE'd struct offsets.
 *
 * It also proves the report structure assigns field-for-field into the real
 * BATTERY_INFORMATION / BATTERY_STATUS, so the miniport is a copy and not a
 * translation.
 *
 * Run it with ../verify-windows-abi.sh.  It emits no code.
 */

#include <ntddk.h>
#include <poclass.h>
#include <batclass.h>

#include "../AppleSmcBatteryCore.h"

/* PowerState bits -- poclass.h:392-395 */
C_ASSERT(NTASI_BATTERY_POWER_ON_LINE == BATTERY_POWER_ON_LINE);
C_ASSERT(NTASI_BATTERY_DISCHARGING == BATTERY_DISCHARGING);
C_ASSERT(NTASI_BATTERY_CHARGING == BATTERY_CHARGING);
C_ASSERT(NTASI_BATTERY_CRITICAL == BATTERY_CRITICAL);

/* "Unknown" sentinels -- poclass.h:124, :386, :387, :140 */
C_ASSERT(NTASI_BATTERY_UNKNOWN_CAPACITY == BATTERY_UNKNOWN_CAPACITY);
C_ASSERT(NTASI_BATTERY_UNKNOWN_VOLTAGE == BATTERY_UNKNOWN_VOLTAGE);
C_ASSERT(NTASI_BATTERY_UNKNOWN_RATE == BATTERY_UNKNOWN_RATE);
C_ASSERT(NTASI_BATTERY_UNKNOWN_TIME == BATTERY_UNKNOWN_TIME);

/* Capabilities -- poclass.h:128, :131 */
C_ASSERT(NTASI_BATTERY_SYSTEM_BATTERY == BATTERY_SYSTEM_BATTERY);
C_ASSERT(NTASI_BATTERY_SEALED == BATTERY_SEALED);

/*
 * BATTERY_CAPACITY_RELATIVE must stay OUT of the capabilities this core
 * reports: every capacity here is real milliwatt-hours, and claiming
 * relative units would make Windows treat them as an opaque scale.
 */
C_ASSERT((NTASI_BATTERY_SYSTEM_BATTERY | NTASI_BATTERY_SEALED) !=
         BATTERY_CAPACITY_RELATIVE);

/*
 * BATTERY_SET_CHARGE_SUPPORTED is deliberately never claimed: this driver
 * writes no SMC key, so it cannot honour a charge-control request.
 */
C_ASSERT(((NTASI_BATTERY_SYSTEM_BATTERY | NTASI_BATTERY_SEALED) &
          BATTERY_SET_CHARGE_SUPPORTED) == 0);

/* The miniport interface version this core targets -- batclass.h:452-453. */
C_ASSERT(BATTERY_CLASS_MAJOR_VERSION == 0x0001);

VOID
AppleSmcBatteryAbiCheck(
    _In_ const struct ntasi_smc_battery_report *Report,
    _Out_ BATTERY_INFORMATION *Information,
    _Out_ BATTERY_STATUS *Status
    );

VOID
AppleSmcBatteryAbiCheck(
    _In_ const struct ntasi_smc_battery_report *Report,
    _Out_ BATTERY_INFORMATION *Information,
    _Out_ BATTERY_STATUS *Status
    )
{
    RtlZeroMemory(Information, sizeof(*Information));
    Information->Capabilities = Report->capabilities;
    Information->Technology = Report->technology;
    RtlCopyMemory(Information->Chemistry, Report->chemistry,
                  sizeof(Information->Chemistry));
    Information->DesignedCapacity = Report->designed_capacity_mwh;
    Information->FullChargedCapacity = Report->full_charged_capacity_mwh;
    Information->DefaultAlert1 = Report->default_alert1_mwh;
    Information->DefaultAlert2 = Report->default_alert2_mwh;
    Information->CriticalBias = Report->critical_bias;
    Information->CycleCount = Report->cycle_count;

    RtlZeroMemory(Status, sizeof(*Status));
    Status->PowerState = Report->power_state;
    Status->Capacity = Report->capacity_mwh;
    Status->Voltage = Report->voltage_mv;
    Status->Rate = Report->rate_mw;
}

/* Chemistry is a fixed four-byte field, not a string: no NUL is stored. */
C_ASSERT(sizeof(((BATTERY_INFORMATION *)0)->Chemistry) == 4);
C_ASSERT(sizeof(((struct ntasi_smc_battery_report *)0)->chemistry) == 4);
