using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using AuroraFanControl.Services;
using CommunityToolkit.Mvvm.ComponentModel;

namespace AuroraFanControl.ViewModels;

// One live power rail (watts) with a fill bar. Battery power is signed:
// positive = charging (into the pack), negative = discharging.
public partial class PowerRailViewModel : ObservableObject
{
    public string Key { get; }
    public string Label { get; }
    private readonly double _barMax;
    private readonly bool _signed;

    [ObservableProperty] private double _watts;
    [ObservableProperty] private double _fillFraction;

    public PowerRailViewModel(string key, string label, double barMax, bool signed = false)
    {
        Key = key;
        Label = label;
        _barMax = barMax <= 0 ? 1 : barMax;
        _signed = signed;
    }

    public string Display => $"{Watts:0.0} W";

    public string Detail => _signed
        ? (Watts >= 0 ? "charging" : "discharging")
        : Key;

    public void Update(double watts)
    {
        Watts = watts;
        FillFraction = Math.Clamp(Math.Abs(watts) / _barMax, 0.02, 1.0);
        OnPropertyChanged(nameof(Display));
        OnPropertyChanged(nameof(Detail));
    }
}

// The "Power" dashboard: probes the candidate rails once, then refreshes the
// responders each poll tick. Reads happen on the poll thread; Apply marshals
// the values back onto the UI thread (same split MainViewModel already uses).
public partial class PowerViewModel : ObservableObject
{
    private readonly ISmc _smc;
    private readonly List<PowerRailViewModel> _rails = new();

    [ObservableProperty] private bool _available;

    public ObservableCollection<PowerRailViewModel> Rails { get; } = new();

    public PowerViewModel(ISmc smc) => _smc = smc;

    // Probe each candidate float rail; keep only the ones that respond with a
    // finite, non-negative, plausible wattage — the power analogue of the temp
    // probe's -40..150 °C gate.
    public void Discover()
    {
        foreach (var r in PowerCatalog.Rails)
        {
            if (!_smc.GetKeyInfo(r.Key, out var size, out var type)) continue;
            if (size != 4 || !type.StartsWith("flt")) continue;
            if (!_smc.ReadFloat(r.Key, out var w)) continue;
            if (!IsPlausibleWatts(w)) continue;
            Add(new PowerRailViewModel(r.Key, r.Label, r.BarMax), w);
        }

        // Battery power (signed s32 milliwatts) — separate width/type from the
        // float rails, so it is probed on its own.
        if (_smc.ReadS32(PowerCatalog.BatteryPowerKey, out var mw) && Math.Abs(mw) < 300_000)
            Add(new PowerRailViewModel(PowerCatalog.BatteryPowerKey, "Battery", 100, signed: true),
                mw / 1000.0);

        Available = Rails.Count > 0;
    }

    private void Add(PowerRailViewModel vm, double initial)
    {
        vm.Update(initial);
        _rails.Add(vm);
        Rails.Add(vm);
    }

    // Poll-thread read: gather raw watt values keyed by SMC key.
    public Dictionary<string, double> Read()
    {
        var vals = new Dictionary<string, double>();
        foreach (var vm in _rails)
        {
            if (vm.Key == PowerCatalog.BatteryPowerKey)
            {
                if (_smc.ReadS32(vm.Key, out var mw)) vals[vm.Key] = mw / 1000.0;
            }
            else if (_smc.ReadFloat(vm.Key, out var w) && IsPlausibleWatts(w))
            {
                vals[vm.Key] = w;
            }
        }
        return vals;
    }

    // UI-thread apply.
    public void Apply(IReadOnlyDictionary<string, double> vals)
    {
        foreach (var vm in _rails)
            if (vals.TryGetValue(vm.Key, out var w))
                vm.Update(w);
    }

    private static bool IsPlausibleWatts(double w)
        => !double.IsNaN(w) && !double.IsInfinity(w) && w >= 0 && w < 1000;
}
