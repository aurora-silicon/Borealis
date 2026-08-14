using System;
using System.Collections.Generic;
using AuroraFanControl.Services;
using CommunityToolkit.Mvvm.ComponentModel;

namespace AuroraFanControl.ViewModels;

public partial class FanViewModel : ObservableObject
{
    private readonly ISmc _smc;
    public int Index { get; }
    public string Name => $"Fan {Index}";

    [ObservableProperty] private float _rpm;
    [ObservableProperty] private float _minRpm;
    [ObservableProperty] private float _maxRpm;
    [ObservableProperty] private bool _auto = true;
    [ObservableProperty] private float _customRpm;

    // The needle angle for the gauge: -120° (min) .. +120° (max).
    public double NeedleAngle
    {
        get
        {
            if (MaxRpm <= MinRpm) return -120;
            var t = Math.Clamp((Rpm - MinRpm) / (MaxRpm - MinRpm), 0, 1);
            return -120 + t * 240;
        }
    }

    public FanPreset SelectedPreset { get; private set; } = FanPreset.All[0];
    public IReadOnlyList<FanPreset> Presets => FanPreset.All;

    public FanViewModel(ISmc smc, int index, float min, float max)
    {
        _smc = smc;
        Index = index;
        MinRpm = min;
        MaxRpm = max;
        CustomRpm = min;
    }

    public void UpdateReadings(float rpm, byte mode)
    {
        Rpm = rpm;
        Auto = mode == 0;
        OnPropertyChanged(nameof(NeedleAngle));
    }

    // Apply a preset. `hottest` is the current max sensor °C, used by Smart Curve.
    public void ApplyPreset(FanPreset preset, double hottest)
    {
        SelectedPreset = preset;
        OnPropertyChanged(nameof(SelectedPreset));
        switch (preset.Kind)
        {
            case FanPreset.PresetKind.Auto:
                _smc.SetFanAuto(Index);
                break;
            case FanPreset.PresetKind.Fixed:
                var rpm = preset.ResolveRpm(MinRpm, MaxRpm);
                CustomRpm = rpm;
                _smc.SetFanTarget(Index, rpm, out _);
                break;
            case FanPreset.PresetKind.Curve:
                _smc.SetFanTarget(Index, FanPreset.CurveRpm(hottest, MinRpm, MaxRpm), out _);
                break;
            case FanPreset.PresetKind.Custom:
                _smc.SetFanTarget(Index, CustomRpm, out _);
                break;
        }
    }

    // Re-evaluate a live preset each poll tick (curve tracks temperature;
    // custom re-asserts the slider so the SMC never falls back to auto).
    public void Tick(double hottest)
    {
        switch (SelectedPreset.Kind)
        {
            case FanPreset.PresetKind.Curve:
                _smc.SetFanTarget(Index, FanPreset.CurveRpm(hottest, MinRpm, MaxRpm), out _);
                break;
            case FanPreset.PresetKind.Custom:
                _smc.SetFanTarget(Index, CustomRpm, out _);
                break;
        }
    }

    public void SetCustom(float rpm)
    {
        CustomRpm = Math.Clamp(rpm, MinRpm, MaxRpm);
        SelectedPreset = FanPreset.All[^1]; // Custom
        OnPropertyChanged(nameof(SelectedPreset));
        _smc.SetFanTarget(Index, CustomRpm, out _);
    }
}
