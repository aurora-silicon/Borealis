using System;
using System.Collections.Generic;

namespace AuroraFanControl.Services;

/// <summary>Picks the SMC backend for the running OS.</summary>
public static class SmcFactory
{
    public static ISmc Create()
    {
        if (OperatingSystem.IsWindows())
            return new WindowsSmc();
        if (OperatingSystem.IsMacOS())
            return new MacSmc();
        return new NullSmc();
    }
}

/// <summary>No SMC present: the app opens, reports "unavailable", shows nothing.</summary>
public sealed class NullSmc : ISmc
{
    public bool SupportsDirectory => false;
    public bool CanWrite => false;
    public bool Open() => false;
    public void Dispose() { }
    public IReadOnlyList<string> EnumerateKeys() => Array.Empty<string>();
    public bool GetKeyInfo(string key, out int size, out string type) { size = 0; type = ""; return false; }
    public bool KeyExists(string key) => false;
    public bool ReadFloat(string key, out float value) { value = 0; return false; }
    public bool ReadU8(string key, out byte value) { value = 0; return false; }
    public bool ReadU16(string key, out ushort value) { value = 0; return false; }
    public bool ReadU32(string key, out uint value) { value = 0; return false; }
    public bool ReadU64(string key, out ulong value) { value = 0; return false; }
    public bool ReadS16(string key, out short value) { value = 0; return false; }
    public bool ReadS32(string key, out int value) { value = 0; return false; }
    public bool ReadString(string key, out string value) { value = ""; return false; }
    public bool SetFanTarget(int fan, float rpm, out float applied) { applied = 0; return false; }
    public bool SetFanAuto(int fan) => false;
    public bool SetChargeLimit(int percent, out int applied) { applied = 0; return false; }
}
