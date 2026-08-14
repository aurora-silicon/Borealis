using System;
using System.Collections.Generic;

namespace AuroraFanControl.Services;

// A fan preset maps to either the firmware's autonomous curve, a fixed
// fraction of the fan's own [Mn, Mx] envelope, or a user-defined temperature
// curve. Fractions keep presets meaningful across fans with different ranges.
public sealed class FanPreset
{
    public required string Name { get; init; }
    public required string Glyph { get; init; }      // segoe-fluent icon
    public required string Blurb { get; init; }
    public PresetKind Kind { get; init; }
    public double Fraction { get; init; }            // Fixed presets: 0..1 of [Mn,Mx]

    public enum PresetKind { Auto, Fixed, Curve, Custom }

    // Resolve a fixed preset to an RPM for a given fan envelope.
    public float ResolveRpm(float min, float max)
        => (float)(min + Math.Clamp(Fraction, 0, 1) * (max - min));

    public static IReadOnlyList<FanPreset> All { get; } = new List<FanPreset>
    {
        new() { Name = "Auto",        Glyph = "", Kind = PresetKind.Auto,
                Blurb = "Firmware curve (SMC decides)" },
        new() { Name = "Silent",      Glyph = "", Kind = PresetKind.Fixed, Fraction = 0.00,
                Blurb = "Minimum RPM — quietest" },
        new() { Name = "Quiet",       Glyph = "", Kind = PresetKind.Fixed, Fraction = 0.25,
                Blurb = "Low, near-silent" },
        new() { Name = "Balanced",    Glyph = "", Kind = PresetKind.Fixed, Fraction = 0.50,
                Blurb = "Half of the fan's range" },
        new() { Name = "Cool",        Glyph = "", Kind = PresetKind.Fixed, Fraction = 0.75,
                Blurb = "High airflow" },
        new() { Name = "Turbo",       Glyph = "", Kind = PresetKind.Fixed, Fraction = 1.00,
                Blurb = "Maximum RPM — full blast" },
        new() { Name = "Smart Curve", Glyph = "", Kind = PresetKind.Curve,
                Blurb = "RPM follows the hottest sensor" },
        new() { Name = "Custom",      Glyph = "", Kind = PresetKind.Custom,
                Blurb = "Set the RPM yourself" },
    };

    // The Smart Curve: linear ramp from Mn at coolTempC to Mx at hotTempC.
    public const double CurveCoolC = 45.0;
    public const double CurveHotC = 90.0;

    public static float CurveRpm(double tempC, float min, float max)
    {
        var t = Math.Clamp((tempC - CurveCoolC) / (CurveHotC - CurveCoolC), 0, 1);
        return (float)(min + t * (max - min));
    }
}
