using System;
using System.Linq;
using Avalonia;
using AuroraFanControl.Services;

namespace AuroraFanControl;

internal static class Program
{
    [System.STAThread]
    public static void Main(string[] args)
    {
        // Headless backend probe for development: `dotnet run -- --smcdump`.
        if (args.Contains("--smcdump"))
        {
            SmcDump();
            return;
        }

        BuildAvaloniaApp().StartWithClassicDesktopLifetime(args);
    }

    private static void SmcDump()
    {
        using var smc = SmcFactory.Create();
        Console.WriteLine($"backend: {smc.GetType().Name}");
        if (!smc.Open())
        {
            Console.WriteLine("open failed");
            return;
        }
        Console.WriteLine($"open ok · canWrite={smc.CanWrite} · directory={smc.SupportsDirectory}");

        Console.WriteLine($"#KEY read: ok={smc.ReadU32("#KEY", out var keyCount)} count={keyCount}");
        Console.WriteLine("direct temp-key probe:");
        foreach (var k in new[] { "Ts0P", "Ts0S", "TB0T", "Tp01", "Tg0T", "TW0P" })
            Console.WriteLine($"  {k}: info={smc.GetKeyInfo(k, out var s, out var t)} sz={s} ty='{t}' " +
                              $"val={(smc.ReadFloat(k, out var v) ? v.ToString("F1") : "-")}");

        var keys = smc.EnumerateKeys();
        Console.WriteLine($"#KEY directory: {keys.Count} keys");

        if (smc.ReadU8("FNum", out var fans))
        {
            Console.WriteLine($"FNum (fan count): {fans}");
            for (int i = 0; i < fans; i++)
            {
                smc.ReadFloat($"F{i}Ac", out var ac);
                smc.ReadFloat($"F{i}Mn", out var mn);
                smc.ReadFloat($"F{i}Mx", out var mx);
                Console.WriteLine($"  fan {i}: {ac:F0} rpm  [min {mn:F0} · max {mx:F0}]");
            }
        }

        var temps = keys.Where(SensorCatalog.IsTemperature).Take(12);
        Console.WriteLine("sample temperatures:");
        foreach (var k in temps)
        {
            if (smc.GetKeyInfo(k, out var sz, out var ty) && sz == 4 && ty.StartsWith("flt")
                && smc.ReadFloat(k, out var c) && c is > -40 and < 150)
                Console.WriteLine($"  {k} ({SensorCatalog.FriendlyName(k)}): {c:F1} °C");
        }
    }

    public static AppBuilder BuildAvaloniaApp() => AppBuilder.Configure<App>()
        .UsePlatformDetect()
        .WithInterFont()
        .LogToTrace();
}
