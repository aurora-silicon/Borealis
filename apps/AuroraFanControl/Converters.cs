using System;
using System.Globalization;
using Avalonia.Data.Converters;

namespace AuroraFanControl;

/// <summary>True when the bound int equals the ConverterParameter — used to
/// show exactly one page for the selected nav index.</summary>
public sealed class IndexToBool : IValueConverter
{
    public static readonly IndexToBool Instance = new();

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        int index = value is int i ? i : 0;
        int want = parameter switch
        {
            int p => p,
            string s when int.TryParse(s, out var p) => p,
            _ => -1
        };
        return index == want;
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();
}

/// <summary>Maps a 0..1 fraction to pixels (fraction × ConverterParameter) — used
/// for the height of the mini per-core temperature bars.</summary>
public sealed class FracToPx : IValueConverter
{
    public static readonly FracToPx Instance = new();

    public object Convert(object? value, Type targetType, object? parameter, CultureInfo culture)
    {
        double f = value is double d ? d : 0;
        double max = parameter switch
        {
            double p => p,
            string s when double.TryParse(s, out var p) => p,
            _ => 1
        };
        return Math.Max(2.0, f * max);
    }

    public object ConvertBack(object? value, Type targetType, object? parameter, CultureInfo culture)
        => throw new NotSupportedException();
}
