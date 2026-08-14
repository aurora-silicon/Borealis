using System;
using System.Collections.ObjectModel;
using Avalonia.Media;
using AuroraFanControl.Services;
using CommunityToolkit.Mvvm.ComponentModel;

namespace AuroraFanControl.ViewModels;

/// <summary>A titled group of sensors (one temperature category) for the raw list.</summary>
public sealed class SensorGroup
{
    public string Name { get; }
    public ObservableCollection<SensorViewModel> Items { get; } = new();
    public string CountText => $"{Items.Count}";
    public SensorGroup(string name) => Name = name;
}

public partial class SensorViewModel : ObservableObject
{
    public string Key { get; }
    public SensorCatalog.Category Category { get; }
    public string CategoryName => Category.ToString();

    // Raw key, not a prettified label — the SMC's own name is the truth.
    public string Name => Key;

    [ObservableProperty] private double _celsius;

    public string Display => $"{Celsius:F1}°";

    // Height fraction for the mini per-core bars (40–95 °C window, floored so an
    // idle core is still a visible sliver).
    public double CoreBar => Math.Clamp((Celsius - 40.0) / 55.0, 0.06, 1.0);

    public IBrush HeatBrush => new SolidColorBrush(Color.Parse(
        Celsius >= 82 ? "#E0564B" :
        Celsius >= 70 ? "#E0A33B" :
        Celsius >= 45 ? "#57B368" : "#4CC2FF"));

    public SensorViewModel(string key)
    {
        Key = key;
        Category = SensorCatalog.Classify(key);
    }

    public void Update(double celsius)
    {
        Celsius = celsius;
        OnPropertyChanged(nameof(Display));
        OnPropertyChanged(nameof(CoreBar));
        OnPropertyChanged(nameof(HeatBrush));
    }
}
