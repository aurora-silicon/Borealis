using System.Collections.Generic;

namespace AuroraFanControl.Services;

// Candidate Apple SMC power/battery keys and their friendly labels, taken from
// the Asahi Linux macsmc stack. Because the exact set is model-specific (the
// Linux driver reads them from per-machine device-tree nodes), these are only
// *candidates*: the UI probes each one and shows only the keys that respond
// with a plausible value, exactly like the temperature-sensor probe.
//
// Provenance:
//   drivers/power/supply/macsmc-power.c   (battery + AC properties, dbg log)
//   arch/arm64/boot/dts/apple/hwmon-common.dtsi   (PSTR/PDTR/PMVR labels)
//   arch/arm64/boot/dts/apple/hwmon-laptop.dtsi   (PHPC, SBAV labels)
//   include/linux/mfd/macsmc.h            (type codes; int reads are raw LE)
public static class PowerCatalog
{
    // A power rail exposed as an IEEE-754 float ("flt ") in watts.
    // BarMax is only a display hint for the little fill bar.
    public readonly record struct Rail(string Key, string Label, double BarMax);

    // Ordered most-important-first. Only responders are shown.
    public static readonly IReadOnlyList<Rail> Rails = new List<Rail>
    {
        new("PSTR", "Total System",      120), // hwmon-common.dtsi "Total System Power"
        new("PDTR", "AC Input (Adapter)", 100), // hwmon-common.dtsi "AC Input Power"
        new("PHPC", "SoC / Heatpipe",      65), // hwmon-laptop.dtsi; SoC heat estimate
        new("PMVR", "3.8 V Rail",          45), // hwmon-common.dtsi "3.8 V Rail Power"
        new("PSVR", "CLVR Rail",           45), // macsmc-power.c dbg ("CLVR")
        new("PPMC", "Main PMU",            25), // macsmc-power.c dbg ("MPMU")
        new("PPSC", "Secondary PMU",       25), // macsmc-power.c dbg ("SPMU")
    };

    // Battery power (B0AP) is signed s32 milliwatts: + charging, - discharging.
    // It is surfaced both on the power dashboard and the battery panel.
    public const string BatteryPowerKey = "B0AP";

    // ---- Battery / AC keys (see macsmc-power.c macsmc_battery_get_property) ----
    public const string ChargePercent = "BUIC"; // u8  0..100  (POWER_SUPPLY_PROP_CAPACITY)
    public const string FullCharge     = "B0FC"; // u16 mAh    (CHARGE_FULL)
    public const string DesignCharge   = "B0DC"; // u16 mAh    (CHARGE_FULL_DESIGN)
    public const string RemainCharge   = "B0RM"; // u16 mAh    (CHARGE_NOW; big-endian on old fw)
    public const string VoltageNow     = "B0AV"; // u16 mV     (VOLTAGE_NOW)
    public const string CurrentNow     = "B0AC"; // s16 mA     (+charge/-discharge)
    public const string CycleCount     = "B0CT"; // u16        (CYCLE_COUNT)
    public const string TimeToEmpty    = "B0TE"; // u16 min    (0xffff = n/a)
    public const string TimeToFull     = "B0TF"; // u16 min    (0xffff = n/a)
    public const string BatteryTempK10 = "B0AT"; // u16 K*10   (-2732 -> C*10)
    public const string DesignMinVolt  = "BITV"; // u16 mV
    public const string BatteryBadFlag = "BBAD"; // flag/u8    (health)
    public const string ModelName      = "BMDN"; // ASCII
    public const string SerialNumber   = "BMSN"; // ASCII

    public const string AcOnline       = "CHIS"; // u32 bool   (ONLINE)
    public const string AdapterPower   = "ACPW"; // u32; input-power-limit (see note)
    public const string AdapterVolt    = "AC-n"; // u16 mV
    public const string AdapterCurrent = "AC-i"; // u16 mA

    // ACPW feeds Linux's INPUT_POWER_LIMIT as `val * 1000` microwatts, i.e. the
    // key is milliwatts. Some firmwares report whole watts instead, so we treat
    // any value above this threshold as milliwatts and scale down. Either way a
    // ~96 W charger displays as ~96 W. (Flagged for live-hardware confirmation.)
    public const double AdapterMilliwattThreshold = 200.0;

    // Throttle / thermal-pressure: the Asahi macsmc stack exposes NO documented
    // throttle or thermal-limit indicator key. These are speculative candidates
    // only; none are confirmed, so the panel degrades to "unavailable" unless one
    // actually responds on live hardware. We never fabricate a throttle state.
    public static readonly IReadOnlyList<string> ThrottleCandidates = new List<string>
    {
        // (intentionally conservative — unconfirmed, probed read-only)
    };
}
