using AuroraFanControl.Services;
using CommunityToolkit.Mvvm.ComponentModel;

namespace AuroraFanControl.ViewModels;

// SMC throttle / thermal-pressure indicator.
//
// The Asahi macsmc stack exposes no documented throttle or thermal-limit key,
// so this is deliberately a graceful scaffold: it probes PowerCatalog's
// (currently unconfirmed) candidate list and, only if one actually responds
// with a 0/1-style value on live hardware, reports Normal/Throttling. Otherwise
// it shows "Unavailable" rather than inventing a throttle state.
public partial class ThrottleViewModel : ObservableObject
{
    private readonly ISmc _smc;
    private string? _key;

    [ObservableProperty] private bool _available;
    [ObservableProperty] private bool _throttling;
    [ObservableProperty] private string _stateText = "Unavailable";
    [ObservableProperty] private string _tooltip =
        "No SMC throttle/thermal-pressure key is exposed on this firmware.";

    public ThrottleViewModel(ISmc smc) => _smc = smc;

    public void Discover()
    {
        foreach (var candidate in PowerCatalog.ThrottleCandidates)
        {
            if (!_smc.KeyExists(candidate)) continue;
            if (!_smc.ReadU8(candidate, out _)) continue;
            _key = candidate;
            Available = true;
            Tooltip = $"Thermal-pressure indicator from SMC key {candidate} (unverified).";
            break;
        }
        Apply(Read());
    }

    // Poll-thread read: the raw indicator byte, or null when unavailable.
    public byte? Read()
    {
        if (_key is null) return null;
        return _smc.ReadU8(_key, out var v) ? v : (byte?)null;
    }

    public void Apply(byte? value)
    {
        if (!Available || value is null)
        {
            StateText = "Unavailable";
            Throttling = false;
            return;
        }
        Throttling = value.Value != 0;
        StateText = Throttling ? "Throttling" : "Normal";
    }
}
