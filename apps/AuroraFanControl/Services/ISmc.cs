using System;
using System.Collections.Generic;

namespace AuroraFanControl.Services;

/// <summary>
/// The SMC operations the UI needs, independent of transport.  Two backends
/// implement it against the SAME Apple SMC key space:
///   • <see cref="WindowsSmc"/> — the AppleSmcGpio driver's diagnostic IOCTL
///     (Windows on Apple Silicon).
///   • <see cref="MacSmc"/> — the macOS AppleSMC IOKit user client, so the UI
///     can be developed and tested on a real Mac against live sensors.
/// Both speak Apple's FourCC keys (temps, F&lt;n&gt;Ac/Mn/Mx/Tg/Md, battery, …)
/// and the little-endian scalar encodings, so the view models never care which
/// one is behind the interface.
/// </summary>
public interface ISmc : IDisposable
{
    bool Open();

    /// <summary>True when the whole key directory can be walked (#KEY + index).</summary>
    bool SupportsDirectory { get; }

    /// <summary>Whether fan/charge writes are possible (false = read-only, e.g. non-root macOS).</summary>
    bool CanWrite { get; }

    IReadOnlyList<string> EnumerateKeys();

    bool GetKeyInfo(string key, out int size, out string type);
    bool KeyExists(string key);

    bool ReadFloat(string key, out float value);
    bool ReadU8(string key, out byte value);
    bool ReadU16(string key, out ushort value);
    bool ReadU32(string key, out uint value);
    bool ReadU64(string key, out ulong value);
    bool ReadS16(string key, out short value);
    bool ReadS32(string key, out int value);
    bool ReadString(string key, out string value);

    bool SetFanTarget(int fan, float rpm, out float applied);
    bool SetFanAuto(int fan);
    bool SetChargeLimit(int percent, out int applied);
}
