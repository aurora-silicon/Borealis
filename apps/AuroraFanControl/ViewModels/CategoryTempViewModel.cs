using System;
using System.Collections.ObjectModel;
using Avalonia.Media;
using CommunityToolkit.Mvvm.ComponentModel;

namespace AuroraFanControl.ViewModels;

/// <summary>
/// One subsystem's temperature, aggregated from all its raw sensors (the
/// hottest wins).  This is the primary, human-scale view — six of these instead
/// of 267 near-identical per-core readings.
/// </summary>
public partial class CategoryTempViewModel : ObservableObject
{
    public string Name { get; }

    // The raw member sensors, so a card can draw a mini per-core bar chart.
    public ObservableCollection<SensorViewModel> Cores { get; } = new();
    public bool HasCores => Cores.Count > 3;

    [ObservableProperty] private double _celsius;
    [ObservableProperty] private int _count;
    [ObservableProperty] private string _hottestName = "";

    public CategoryTempViewModel(string name) => Name = name;

    public string Display => Celsius > 0 ? $"{Celsius:F0}°" : "—";
    public string Subtitle => string.IsNullOrEmpty(HottestName) ? "" : $"peak · {HottestName}";

    // Bar fill across a 25–95 °C operating window.
    public double HeatFraction => Math.Clamp((Celsius - 25.0) / 70.0, 0.03, 1.0);

    // Calm below 70, amber to ~82, red above — so normal load looks quiet and
    // only genuine heat draws the eye.
    public IBrush HeatBrush => new SolidColorBrush(Color.Parse(
        Celsius >= 82 ? "#E0564B" :
        Celsius >= 70 ? "#E0A33B" :
        Celsius >= 45 ? "#57B368" : "#4CC2FF"));

    public void Update(double celsius, int count, string hottest)
    {
        Celsius = celsius;
        Count = count;
        HottestName = hottest;
        OnPropertyChanged(nameof(Display));
        OnPropertyChanged(nameof(Subtitle));
        OnPropertyChanged(nameof(HeatFraction));
        OnPropertyChanged(nameof(HeatBrush));
    }
}
