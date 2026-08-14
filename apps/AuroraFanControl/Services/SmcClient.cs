using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace AuroraFanControl.Services;

// User-mode client for the AppleSmcGpio diagnostic surface (ACPI\NTAS0052).
// The wire contract is identical to the proven fanctl.ps1 / smcdiag.ps1
// P/Invoke: open GUID_DEVINTERFACE_APPLE_SMC and send
// IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION (0x480008) with the v3 diag struct.
// Nothing here can drive a GPIO pin; the only writes are the fan target/mode
// functions the driver clamps to the firmware's own envelope.
public sealed class WindowsSmc : ISmc
{
    private const uint IOCTL = 0x480008;
    private const uint DIAG_VERSION = 3;

    // The driver clamps and applies writes; the Windows transport is always
    // capable of them (unlike the non-root macOS backend).
    public bool CanWrite => true;

    private const uint FN_GET_STATUS = 1;
    private const uint FN_READ_KEY = 2;
    private const uint FN_GET_KEY_INFO = 3;
    private const uint FN_SET_FAN_TARGET = 4;
    private const uint FN_SET_FAN_AUTO = 5;
    private const uint FN_GET_KEY_BY_INDEX = 6;
    private const uint FN_SET_CHARGE_LIMIT = 7;

    private static readonly Guid AppleSmcInterface =
        new("7f3ea6f2-96a4-4c0f-b6a8-2a8a55e0be26");

    private SafeFileHandleNative _handle = SafeFileHandleNative.Invalid;

    public bool IsOpen => !_handle.IsInvalid;
    public bool SupportsDirectory { get; private set; }

    public bool Open()
    {
        Close();
        var path = FindInterfacePath();
        if (path is null)
            return false;
        _handle = CreateFileW(path, 0xC0000000u, 3u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);
        return IsOpen;
    }

    public void Close()
    {
        if (!_handle.IsInvalid)
            _handle.Dispose();
        _handle = SafeFileHandleNative.Invalid;
    }

    public void Dispose() => Close();

    // ---- typed operations ------------------------------------------------

    public bool GetStatus(out uint sessionUp, out uint crashed, out ulong shmem)
    {
        sessionUp = crashed = 0;
        shmem = 0;
        var input = BuildInput(FN_GET_STATUS);
        if (!Call(input, out var output))
            return false;
        sessionUp = BitConverter.ToUInt32(output, 0);
        crashed = BitConverter.ToUInt32(output, 4);
        shmem = BitConverter.ToUInt64(output, 8);
        return true;
    }

    // Firmware width + 4-char type code for a key ("flt ", "ui8 ", ...).
    public bool GetKeyInfo(string key, out int size, out string type)
    {
        size = 0;
        type = "";
        var input = BuildInput(FN_GET_KEY_INFO, key: key);
        if (!Call(input, out var output))
            return false;
        size = (int)BitConverter.ToUInt32(output, 68);
        type = Encoding.ASCII.GetString(output, 72, 4);
        return size is > 0 and <= 32;
    }

    public bool ReadKey(string key, int size, out byte[] data)
    {
        data = Array.Empty<byte>();
        if (size is < 1 or > 32)
            return false;
        var input = BuildInput(FN_READ_KEY, key: key, size: (uint)size);
        if (!Call(input, out var output))
            return false;
        data = new byte[size];
        Array.Copy(output, 36, data, 0, size);
        return true;
    }

    // Convenience readers for the two SMC scalar shapes we display.
    public bool ReadFloat(string key, out float value)
    {
        value = 0;
        if (!ReadKey(key, 4, out var d) || d.Length != 4)
            return false;
        value = BitConverter.ToSingle(d, 0);
        return true;
    }

    public bool ReadU8(string key, out byte value)
    {
        value = 0;
        if (!ReadKey(key, 1, out var d) || d.Length != 1)
            return false;
        value = d[0];
        return true;
    }

    public bool ReadU32(string key, out uint value)
    {
        value = 0;
        if (!ReadKey(key, 4, out var d) || d.Length != 4)
            return false;
        value = BitConverter.ToUInt32(d, 0);
        return true;
    }

    // The macsmc power/battery keys use these extra widths. The SMC stores
    // integers in native little-endian (the Linux macsmc helpers memcpy them
    // straight into typed variables), so BitConverter decodes them 1:1 — the
    // same contract the working ReadFloat/ReadU32 paths already rely on.
    public bool ReadU16(string key, out ushort value)
    {
        value = 0;
        if (!ReadKey(key, 2, out var d) || d.Length != 2)
            return false;
        value = BitConverter.ToUInt16(d, 0);
        return true;
    }

    public bool ReadS16(string key, out short value)
    {
        value = 0;
        if (!ReadKey(key, 2, out var d) || d.Length != 2)
            return false;
        value = BitConverter.ToInt16(d, 0);
        return true;
    }

    public bool ReadS32(string key, out int value)
    {
        value = 0;
        if (!ReadKey(key, 4, out var d) || d.Length != 4)
            return false;
        value = BitConverter.ToInt32(d, 0);
        return true;
    }

    public bool ReadU64(string key, out ulong value)
    {
        value = 0;
        if (!ReadKey(key, 8, out var d) || d.Length != 8)
            return false;
        value = BitConverter.ToUInt64(d, 0);
        return true;
    }

    // ASCII string keys (battery model/serial: BMDN, BMSN). Uses the key's own
    // firmware width, then trims trailing NUL/space padding.
    public bool ReadString(string key, out string value)
    {
        value = "";
        if (!GetKeyInfo(key, out var size, out _) || size is < 1 or > 32)
            return false;
        if (!ReadKey(key, size, out var d))
            return false;
        value = Encoding.ASCII.GetString(d).Trim('\0', ' ');
        return value.Length > 0;
    }

    // Cheap read-only existence/plausibility probe, mirroring the temp probe:
    // a key "responds" when the firmware returns a sane width for it.
    public bool KeyExists(string key)
        => GetKeyInfo(key, out _, out _);

    // Force fan to a fixed RPM (mode 1). The driver clamps into [Mn, Mx];
    // the applied value comes back so the UI can reflect the real setpoint.
    public bool SetFanTarget(int fan, float rpm, out float applied)
    {
        applied = 0;
        var input = BuildInput(FN_SET_FAN_TARGET, fanIndex: (uint)fan,
            targetRpmBits: BitConverter.SingleToUInt32Bits(rpm));
        if (!Call(input, out var output))
            return false;
        applied = BitConverter.ToSingle(output, 36);
        return true;
    }

    // Return the fan to the SMC's autonomous curve (mode 0).
    public bool SetFanAuto(int fan)
    {
        var input = BuildInput(FN_SET_FAN_AUTO, fanIndex: (uint)fan);
        return Call(input, out _);
    }

    // Battery charge limit (diag Function 7). The percent (0..100) rides in the
    // Size field @12 — the same slot GET_KEY_INFO/READ_KEY use for a length —
    // and 0 or 100 both mean "no limit, charge to full". The driver echoes the
    // percent it actually programmed back as a uint32 in Data[0..3] @36.
    // Returns false when the driver predates Function 7 or the SMC lacks the
    // charge-limit key, so the caller can disable the control instead of crashing.
    public bool SetChargeLimit(int percent, out int applied)
    {
        applied = 0;
        var clamped = (uint)Math.Clamp(percent, 0, 100);
        var input = BuildInput(FN_SET_CHARGE_LIMIT, size: clamped);
        if (!Call(input, out var output))
            return false;
        applied = BitConverter.ToInt32(output, 36);
        return true;
    }

    // Walk the whole SMC key directory: #KEY count, then each name by index.
    // Falls back to false if the driver predates GET_KEY_BY_INDEX (v0.4).
    public IReadOnlyList<string> EnumerateKeys()
    {
        var keys = new List<string>();
        if (!ReadU32("#KEY", out var count) || count == 0 || count > 4096)
        {
            SupportsDirectory = false;
            return keys;
        }
        for (uint i = 0; i < count; i++)
        {
            var input = BuildInput(FN_GET_KEY_BY_INDEX, size: i);
            if (!Call(input, out var output))
            {
                SupportsDirectory = false;
                return keys; // old driver: bail, caller uses the probe list
            }
            var name = Encoding.ASCII.GetString(output, 36, 4).TrimEnd('\0', ' ');
            if (name.Length == 4)
                keys.Add(name);
        }
        SupportsDirectory = true;
        return keys;
    }

    // ---- wire plumbing ---------------------------------------------------

    private static byte[] BuildInput(uint function, string? key = null,
        uint size = 0, uint fanIndex = 0, uint targetRpmBits = 0)
    {
        var buf = new byte[24];
        BitConverter.GetBytes(DIAG_VERSION).CopyTo(buf, 0);
        BitConverter.GetBytes(function).CopyTo(buf, 4);
        if (key is not null)
        {
            var padded = key.PadRight(4).Substring(0, 4);
            Encoding.ASCII.GetBytes(padded).CopyTo(buf, 8);
        }
        BitConverter.GetBytes(size).CopyTo(buf, 12);
        BitConverter.GetBytes(fanIndex).CopyTo(buf, 16);
        BitConverter.GetBytes(targetRpmBits).CopyTo(buf, 20);
        return buf;
    }

    private bool Call(byte[] input, out byte[] output)
    {
        output = new byte[80];
        if (_handle.IsInvalid)
            return false;
        return DeviceIoControl(_handle.Handle, IOCTL, input, (uint)input.Length,
            output, (uint)output.Length, out _, IntPtr.Zero);
    }

    private static string? FindInterfacePath()
    {
        var guid = AppleSmcInterface;
        if (CM_Get_Device_Interface_List_SizeW(out var len, ref guid, null, 0) != 0 || len <= 1)
            return null;
        var buffer = new char[len];
        if (CM_Get_Device_Interface_ListW(ref guid, null, buffer, len, 0) != 0)
            return null;
        var all = new string(buffer);
        var end = all.IndexOf('\0');
        return end > 0 ? all.Substring(0, end) : null;
    }

    // ---- native ----------------------------------------------------------

    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
    private static extern int CM_Get_Device_Interface_List_SizeW(
        out uint len, ref Guid guid, string? deviceId, uint flags);

    [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
    private static extern int CM_Get_Device_Interface_ListW(
        ref Guid guid, string? deviceId, char[] buffer, uint bufferLen, uint flags);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandleNative CreateFileW(string name, uint access,
        uint share, IntPtr sa, uint disposition, uint flags, IntPtr template);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(IntPtr handle, uint code,
        byte[] input, uint inputLen, byte[] output, uint outputLen,
        out uint returned, IntPtr overlapped);

    private sealed class SafeFileHandleNative :
        Microsoft.Win32.SafeHandles.SafeHandleZeroOrMinusOneIsInvalid
    {
        public static SafeFileHandleNative Invalid => new();
        public IntPtr Handle => handle;
        public SafeFileHandleNative() : base(true) { }
        protected override bool ReleaseHandle() => CloseHandle(handle);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CloseHandle(IntPtr handle);
    }
}
