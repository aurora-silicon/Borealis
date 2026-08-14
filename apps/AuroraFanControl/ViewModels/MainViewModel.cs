using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using AuroraFanControl.Services;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;

namespace AuroraFanControl.ViewModels;

public partial class MainViewModel : ObservableObject
{
    private readonly ISmc _smc = SmcFactory.Create();
    private readonly Dictionary<string, SensorViewModel> _byKey = new();
    private readonly List<int> _catSubsystem = new(); // subsystem index per Categories entry
    private CancellationTokenSource? _cts;

    [ObservableProperty] private string _statusText = "Connecting…";
    [ObservableProperty] private bool _connected;
    [ObservableProperty] private double _hottest;
    [ObservableProperty] private string _hottestName = "—";
    [ObservableProperty] private int _selectedPage; // 0 Sensors · 1 Fans · 2 Battery · 3 Power

    public ObservableCollection<FanViewModel> Fans { get; } = new();
    public ObservableCollection<SensorViewModel> Sensors { get; } = new();
    public ObservableCollection<SensorGroup> SensorGroups { get; } = new();
    public ObservableCollection<CategoryTempViewModel> Categories { get; } = new();
    // Cards split by richness: CPU/GPU (many cores → mini bar chart) vs the
    // single-reading subsystems (battery, ssd, wifi …).
    public ObservableCollection<CategoryTempViewModel> HeroCategories { get; } = new();
    public ObservableCollection<CategoryTempViewModel> MiniCategories { get; } = new();
    public IReadOnlyList<FanPreset> Presets => FanPreset.All;

    // New SMC feature panels. All share the one SmcClient and the 1 s poll loop.
    public PowerViewModel Power { get; }
    public BatteryViewModel Battery { get; }
    public ThrottleViewModel Throttle { get; }

    public MainViewModel()
    {
        Power = new PowerViewModel(_smc);
        Battery = new BatteryViewModel(_smc);
        Throttle = new ThrottleViewModel(_smc);
        // Dev screenshot helper: start on a specific tab (0 Thermals, 1 Battery,
        // 2 Power) without needing UI automation.
        if (int.TryParse(Environment.GetEnvironmentVariable("AURORA_START_PAGE"), out var p)
            && p is >= 0 and <= 2)
            _selectedPage = p;
    }

    // Probe list used only when the driver predates GET_KEY_BY_INDEX (< 0.5).
    private static readonly string[] ProbeKeys =
    {
        "Tp01","Tp05","Tp09","Tp0D","Tp0X","Tp0b","Tp0f","Tp0j",
        "Tg0T","Tg0D","TG0H","TH0x","TH1x","TB0T","TB1T","TB2T",
        "Ts0P","Ts0S","Ts0T","TW0P","Ta0P","TaLP","TaRP","TCHP","TN0D","Tm0P",
    };

    public void Start()
    {
        if (!_smc.Open())
        {
            StatusText = "AppleSmcGpio interface not found (driver not started?)";
            return;
        }
        Discover();
        _cts = new CancellationTokenSource();
        _ = PollLoop(_cts.Token);
    }

    public void Stop()
    {
        _cts?.Cancel();
        _smc.Dispose();
    }

    private void Discover()
    {
        // Fans: the firmware's own count, with each fan's [Mn, Mx] envelope.
        if (_smc.ReadU8("FNum", out var fanCount))
        {
            for (int i = 0; i < fanCount && i < 8; i++)
            {
                _smc.ReadFloat($"F{i}Mn", out var min);
                _smc.ReadFloat($"F{i}Mx", out var max);
                Fans.Add(new FanViewModel(_smc, i, min, max));
            }
        }

        // Temperatures: walk the whole key directory if the driver supports it,
        // else fall back to probing the known Apple-Silicon sensor keys.
        var keys = _smc.EnumerateKeys();
        IEnumerable<string> candidates = _smc.SupportsDirectory
            ? keys.Where(SensorCatalog.IsTemperature)
            : ProbeKeys;

        foreach (var key in candidates)
        {
            if (_byKey.ContainsKey(key)) continue;
            if (!_smc.GetKeyInfo(key, out var size, out var type)) continue;
            if (size != 4 || !type.StartsWith("flt")) continue;
            if (!_smc.ReadFloat(key, out var c)) continue;
            if (c is < 10 or > 115) continue; // reject junk / unpopulated slots
            var vm = new SensorViewModel(key);
            vm.Update(c);
            _byKey[key] = vm;
        }

        foreach (var vm in _byKey.Values
                     .OrderBy(v => v.Category).ThenBy(v => v.Key))
            Sensors.Add(vm);

        // Group by category so a wall of per-core CPU sensors reads as one
        // titled section instead of 200 identical tiles.
        foreach (var g in _byKey.Values
                     .GroupBy(v => v.Category)
                     .OrderBy(g => g.Key))
        {
            var group = new SensorGroup(CategoryTitle(g.Key));
            foreach (var vm in g.OrderBy(v => v.Key))
                group.Items.Add(vm);
            SensorGroups.Add(group);
        }

        // Summary cards: one per subsystem that actually has sensors on this
        // machine, aggregating the hottest reading (see RecomputeCategories).
        for (int i = 0; i < SensorCatalog.Subsystems.Length; i++)
        {
            var (name, _) = SensorCatalog.Subsystems[i];
            var members = _byKey.Values
                .Where(v => SensorCatalog.SubsystemIndex(v.Key) == i)
                .OrderBy(v => v.Key)
                .ToList();
            if (members.Count == 0)
                continue;

            var cat = new CategoryTempViewModel(name);
            foreach (var m in members)
                cat.Cores.Add(m);
            Categories.Add(cat);
            _catSubsystem.Add(i);
            // CPU (0) and GPU (1) get the big bar-chart hero cards; everything
            // else is a compact number tile.
            if (i <= 1 && cat.Cores.Count > 1) HeroCategories.Add(cat);
            else MiniCategories.Add(cat);
        }
        RecomputeCategories();

        // Power dashboard, battery panel and throttle pill: each probes its own
        // candidate keys and shows only what the firmware actually answers.
        Power.Discover();
        Battery.Discover();
        Throttle.Discover();

        Connected = true;
        StatusText = _smc.SupportsDirectory
            ? $"Connected · {Fans.Count} fans · {Sensors.Count} sensors (full directory)"
            : $"Connected · {Fans.Count} fans · {Sensors.Count} sensors (probed)";
    }

    private async Task PollLoop(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            // Do the blocking IOCTL reads off the UI thread, then marshal back.
            var snapshot = await Task.Run(ReadAll, ct).ConfigureAwait(false);
            await Dispatcher.UIThread.InvokeAsync(() => Apply(snapshot));
            try { await Task.Delay(1000, ct); } catch (TaskCanceledException) { break; }
        }
    }

    private Snapshot ReadAll()
    {
        var temps = new Dictionary<string, double>();
        foreach (var key in _byKey.Keys)
            if (_smc.ReadFloat(key, out var c)) temps[key] = c;

        var fans = new List<(int idx, float rpm, byte mode)>();
        foreach (var f in Fans)
        {
            _smc.ReadFloat($"F{f.Index}Ac", out var rpm);
            _smc.ReadU8($"F{f.Index}Md", out var mode);
            fans.Add((f.Index, rpm, mode));
        }

        var power = Power.Read();
        var battery = Battery.Read();
        var throttle = Throttle.Read();
        return new Snapshot(temps, fans, power, battery, throttle);
    }

    private void Apply(Snapshot snap)
    {
        double hottest = double.MinValue;
        string hottestName = "—";
        foreach (var vm in Sensors)
        {
            if (!snap.Temps.TryGetValue(vm.Key, out var c)) continue;
            vm.Update(c);
            if (c > hottest) { hottest = c; hottestName = vm.Name; }
        }
        if (hottest > double.MinValue)
        {
            Hottest = hottest;
            HottestName = hottestName;
        }
        RecomputeCategories();

        foreach (var (idx, rpm, mode) in snap.Fans)
        {
            var fan = Fans.FirstOrDefault(f => f.Index == idx);
            fan?.UpdateReadings(rpm, mode);
            fan?.Tick(Hottest); // re-assert live curve/custom presets
        }

        Power.Apply(snap.Power);
        Battery.Apply(snap.Battery);
        Throttle.Apply(snap.Throttle);
    }

    public void ApplyPresetToAll(FanPreset preset)
    {
        foreach (var fan in Fans)
            fan.ApplyPreset(preset, Hottest);
    }

    // Roll each subsystem up to its hottest member for the summary cards.
    private void RecomputeCategories()
    {
        foreach (var cat in Categories)
        {
            double max = double.MinValue;
            string hot = "";
            foreach (var s in cat.Cores)
                if (s.Celsius > max) { max = s.Celsius; hot = s.Key; }
            if (max > double.MinValue)
                cat.Update(max, cat.Cores.Count, hot);
        }
    }

    private static string CategoryTitle(SensorCatalog.Category c) => c switch
    {
        SensorCatalog.Category.Cpu => "CPU",
        SensorCatalog.Category.Gpu => "GPU",
        SensorCatalog.Category.Storage => "Storage",
        SensorCatalog.Category.Battery => "Battery",
        SensorCatalog.Category.Power => "Power",
        SensorCatalog.Category.Wireless => "Wireless",
        SensorCatalog.Category.System => "System",
        _ => "Other",
    };

    private readonly record struct Snapshot(
        Dictionary<string, double> Temps,
        List<(int idx, float rpm, byte mode)> Fans,
        Dictionary<string, double> Power,
        Readings Battery,
        byte? Throttle);
}
