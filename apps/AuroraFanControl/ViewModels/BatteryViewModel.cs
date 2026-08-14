using System;
using AuroraFanControl.Services;
using CommunityToolkit.Mvvm.ComponentModel;

namespace AuroraFanControl.ViewModels;

// Battery health + the charge-limit write control. All telemetry is read-only
// and refreshed on the poll tick; the charge-limit fields are user-owned and
// are never touched by polling. Keys and scaling come straight from the Asahi
// macsmc-power.c battery/AC property table (see PowerCatalog for provenance).
public partial class BatteryViewModel : ObservableObject
{
    private readonly ISmc _smc;

    public BatteryViewModel(ISmc smc) => _smc = smc;

    // ---- presence ----
    [ObservableProperty] private bool _available;
    [ObservableProperty] private string _modelName = "Battery";

    // ---- live telemetry ----
    [ObservableProperty] private double _chargePercent;      // BUIC 0..100
    [ObservableProperty] private double _healthPercent;      // B0FC / B0DC
    [ObservableProperty] private int _fullChargeCapacity;    // B0FC mAh
    [ObservableProperty] private int _designCapacity;        // B0DC mAh
    [ObservableProperty] private int _remainingCapacity;     // B0RM mAh
    [ObservableProperty] private double _voltage;            // B0AV -> V
    [ObservableProperty] private double _current;            // B0AC -> A (signed)
    [ObservableProperty] private double _powerWatts;         // B0AP -> W (signed)
    [ObservableProperty] private int _cycleCount;            // B0CT
    [ObservableProperty] private double _temperature;        // B0AT -> °C
    [ObservableProperty] private string _statusText = "—";
    [ObservableProperty] private string _healthText = "—";
    [ObservableProperty] private string _timeRemaining = "—";

    // ---- adapter ----
    [ObservableProperty] private bool _adapterConnected;
    [ObservableProperty] private double _adapterWatts;
    [ObservableProperty] private string _adapterText = "Not connected";

    // ---- charge-limit control (write; user-initiated only) ----
    [ObservableProperty] private bool _chargeLimitSupported;
    [ObservableProperty] private bool _chargeLimitEnabled;
    [ObservableProperty] private int _chargeLimitPercent = 80;
    [ObservableProperty] private int _chargeLimitApplied;
    [ObservableProperty] private string _chargeLimitStatus = "Charging to full";
    [ObservableProperty] private string _chargeLimitTooltip =
        "Caps charging at the chosen level to reduce long-term battery wear.";

    // Presence flags so display strings can hide fields the firmware omits.
    private bool _hasCapacity, _hasCurrent, _hasPower, _hasCycles, _hasTemp;

    public string CapacityDisplay =>
        _hasCapacity ? $"{FullChargeCapacity} / {DesignCapacity} mAh" : "—";
    public string CurrentDisplay =>
        _hasCurrent ? $"{Current:+0.00;-0.00} A" : "—";
    public string PowerDisplay =>
        _hasPower ? $"{PowerWatts:+0.0;-0.0} W" : "—";
    public string VoltageDisplay => Voltage > 0 ? $"{Voltage:0.00} V" : "—";
    public string CyclesDisplay => _hasCycles ? CycleCount.ToString() : "—";
    public string TempDisplay => _hasTemp ? $"{Temperature:0.0} °C" : "—";
    public double HealthFillFraction => Math.Clamp(HealthPercent / 100.0, 0.02, 1.0);
    public double ChargeFillFraction => Math.Clamp(ChargePercent / 100.0, 0.02, 1.0);

    // Read-only capability + baseline read. B0AV is the fundamental key the
    // Linux driver uses to decide the battery exists, so we gate on it too.
    public void Discover()
    {
        if (!_smc.ReadU16(PowerCatalog.VoltageNow, out _))
        {
            Available = false;
            ChargeLimitSupported = false;
            ChargeLimitStatus = "No battery detected";
            return;
        }
        Available = true;

        if (_smc.ReadString(PowerCatalog.ModelName, out var name))
            ModelName = name;

        // The charge-limit write goes through diag Function 7 regardless of the
        // firmware's CHWA/CHLS naming, but if neither limit key is present the
        // feature almost certainly is not wired — start disabled with a hint.
        ChargeLimitSupported = _smc.KeyExists("CHWA") || _smc.KeyExists("CHLS")
                               || _smc.KeyExists("CHLM");
        if (!ChargeLimitSupported)
            ChargeLimitTooltip =
                "This firmware/driver does not expose a charge-limit key. " +
                "The control is disabled; applying it would have no effect.";

        Apply(Read());
    }

    // A raw snapshot read on the poll thread.
    public Readings Read()
    {
        var r = new Readings();
        if (_smc.ReadU8(PowerCatalog.ChargePercent, out var soc)) { r.ChargePercent = soc; r.HasSoc = true; }
        if (_smc.ReadU16(PowerCatalog.FullCharge, out var fcc)) { r.FullCharge = fcc; r.HasFcc = true; }
        if (_smc.ReadU16(PowerCatalog.DesignCharge, out var dc)) { r.DesignCharge = dc; r.HasDc = true; }
        if (_smc.ReadU16(PowerCatalog.RemainCharge, out var rm)) { r.Remaining = rm; r.HasRm = true; }
        if (_smc.ReadU16(PowerCatalog.VoltageNow, out var mv)) { r.MilliVolts = mv; r.HasVolt = true; }
        if (_smc.ReadS16(PowerCatalog.CurrentNow, out var ma)) { r.MilliAmps = ma; r.HasCurrent = true; }
        if (_smc.ReadS32(PowerCatalog.BatteryPowerKey, out var mw)) { r.MilliWatts = mw; r.HasPower = true; }
        if (_smc.ReadU16(PowerCatalog.CycleCount, out var ct)) { r.Cycles = ct; r.HasCycles = true; }
        if (_smc.ReadU16(PowerCatalog.TimeToEmpty, out var te)) r.MinsToEmpty = te;
        if (_smc.ReadU16(PowerCatalog.TimeToFull, out var tf)) r.MinsToFull = tf;
        if (_smc.ReadU16(PowerCatalog.BatteryTempK10, out var k10)) { r.TempK10 = k10; r.HasTemp = true; }
        if (_smc.ReadU8(PowerCatalog.BatteryBadFlag, out var bad)) { r.Bad = bad != 0; r.HasHealthFlag = true; }
        if (_smc.ReadU32(PowerCatalog.AcOnline, out var ac)) { r.AcOnline = ac != 0; r.HasAc = true; }
        if (_smc.ReadU32(PowerCatalog.AdapterPower, out var apw)) { r.AdapterRaw = apw; r.HasAdapterPower = true; }
        return r;
    }

    // UI-thread apply — only telemetry, never the user's charge-limit inputs.
    public void Apply(Readings r)
    {
        if (r.HasSoc) ChargePercent = r.ChargePercent;
        _hasCapacity = r.HasFcc && r.HasDc;
        if (r.HasFcc) FullChargeCapacity = r.FullCharge;
        if (r.HasDc) DesignCapacity = r.DesignCharge;
        if (r.HasRm) RemainingCapacity = r.Remaining;
        if (_hasCapacity && r.DesignCharge > 0)
            HealthPercent = Math.Clamp(100.0 * r.FullCharge / r.DesignCharge, 0, 100);

        if (r.HasVolt) Voltage = r.MilliVolts / 1000.0;
        _hasCurrent = r.HasCurrent;
        if (r.HasCurrent) Current = r.MilliAmps / 1000.0;
        _hasPower = r.HasPower;
        if (r.HasPower) PowerWatts = r.MilliWatts / 1000.0;
        _hasCycles = r.HasCycles;
        if (r.HasCycles) CycleCount = r.Cycles;
        _hasTemp = r.HasTemp;
        if (r.HasTemp) Temperature = (r.TempK10 - 2732) / 10.0;

        AdapterConnected = r.HasAc && r.AcOnline;
        if (r.HasAdapterPower) AdapterWatts = NormalizeAdapterWatts(r.AdapterRaw);
        AdapterText = AdapterConnected
            ? (r.HasAdapterPower && AdapterWatts > 0 ? $"Connected · {AdapterWatts:0} W" : "Connected")
            : "Not connected";

        HealthText = r.HasHealthFlag ? (r.Bad ? "Service recommended" : "Good")
                   : (_hasCapacity ? (HealthPercent >= 80 ? "Good" : "Worn") : "—");
        StatusText = DeriveStatus(r);
        TimeRemaining = DeriveTime(r);

        OnPropertyChanged(nameof(CapacityDisplay));
        OnPropertyChanged(nameof(CurrentDisplay));
        OnPropertyChanged(nameof(PowerDisplay));
        OnPropertyChanged(nameof(VoltageDisplay));
        OnPropertyChanged(nameof(CyclesDisplay));
        OnPropertyChanged(nameof(TempDisplay));
        OnPropertyChanged(nameof(HealthFillFraction));
        OnPropertyChanged(nameof(ChargeFillFraction));
    }

    private string DeriveStatus(Readings r)
    {
        if (!AdapterConnected) return "On battery";
        if (r.HasCurrent && r.MilliAmps > 50) return "Charging";
        if (ChargePercent >= 95) return "Fully charged";
        if (r.HasCurrent && r.MilliAmps < -50) return "Discharging (on AC)";
        return "Not charging";
    }

    private string DeriveTime(Readings r)
    {
        // 0xffff means the gas gauge has no estimate yet.
        if (AdapterConnected && r.MinsToFull is > 0 and < 0xffff)
            return $"{Fmt(r.MinsToFull)} to full";
        if (!AdapterConnected && r.MinsToEmpty is > 0 and < 0xffff)
            return $"{Fmt(r.MinsToEmpty)} remaining";
        return "—";
    }

    private static string Fmt(int mins) => mins >= 60 ? $"{mins / 60}h {mins % 60:00}m" : $"{mins}m";

    private static double NormalizeAdapterWatts(uint raw)
        => raw >= PowerCatalog.AdapterMilliwattThreshold ? raw / 1000.0 : raw;

    // ---- charge-limit write (invoked only from the UI, never on start) ----
    public void ApplyChargeLimit()
    {
        // 0/100 both mean "no limit"; we send 100 when the toggle is off.
        int want = ChargeLimitEnabled ? Math.Clamp(ChargeLimitPercent, 50, 100) : 100;
        if (!_smc.SetChargeLimit(want, out var applied))
        {
            ChargeLimitSupported = false;
            ChargeLimitEnabled = false;
            ChargeLimitStatus = "Not supported by this driver";
            ChargeLimitTooltip =
                "The SET_CHARGE_LIMIT function (diag 7) was rejected — older " +
                "driver or the charge-limit key is absent on this machine.";
            return;
        }
        ChargeLimitApplied = applied;
        ChargeLimitStatus = (applied == 0 || applied >= 100)
            ? "No limit · charging to full"
            : $"Limiting charge to {applied}%";
    }
}

// Raw battery snapshot read off the UI thread; presence flags mirror the way
// the firmware may omit any given key.
public struct Readings
{
    public int ChargePercent; public bool HasSoc;
    public int FullCharge; public bool HasFcc;
    public int DesignCharge; public bool HasDc;
    public int Remaining; public bool HasRm;
    public int MilliVolts; public bool HasVolt;
    public int MilliAmps; public bool HasCurrent;
    public int MilliWatts; public bool HasPower;
    public int Cycles; public bool HasCycles;
    public int MinsToEmpty; public int MinsToFull;
    public int TempK10; public bool HasTemp;
    public bool Bad; public bool HasHealthFlag;
    public bool AcOnline; public bool HasAc;
    public uint AdapterRaw; public bool HasAdapterPower;
}
