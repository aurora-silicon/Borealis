using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Text;

namespace AuroraFanControl.Services;

/// <summary>
/// macOS backend: talks to the AppleSMC IOKit user client, the same interface
/// iStat Menus / Mac Fan Control use.  Reads (sensors, fans, battery) work as a
/// normal user; writes (fan target/mode) require root, so <see cref="CanWrite"/>
/// reflects whether the connection was opened with privilege.
///
/// Wire format is Apple's classic SMCKeyData_t (80 bytes) carried by
/// IOConnectCallStructMethod selector 2 (KERNEL_INDEX_SMC).  A read is two
/// calls — READ_KEYINFO (9) for the width/type, then READ_BYTES (5) — exactly
/// as the widely-used smc.c does.  The SMC stores Apple-Silicon scalars little
/// endian, matching what the Windows driver reads, so decoding is identical.
/// </summary>
[SupportedOSPlatform("macos")]
public sealed class MacSmc : ISmc
{
    private const string IOKit = "/System/Library/Frameworks/IOKit.framework/IOKit";
    private const string LibSystem = "/usr/lib/libSystem.B.dylib";

    private const uint KERNEL_INDEX_SMC = 2;
    private const byte CMD_READ_BYTES = 5;
    private const byte CMD_WRITE_BYTES = 6;
    private const byte CMD_READ_INDEX = 8;
    private const byte CMD_READ_KEYINFO = 9;

    // SMCKeyData_t field offsets (natural alignment => sizeof == 80).
    private const int STRUCT_SIZE = 80;
    private const int OFF_KEY = 0;   // u32 FourCC (little-endian in memory)
    private const int OFF_KEYINFO_SIZE = 28;  // u32 dataSize
    private const int OFF_KEYINFO_TYPE = 32;  // u32 dataType FourCC
    private const int OFF_RESULT = 40;  // u8
    private const int OFF_DATA8 = 42;  // u8  (command)
    private const int OFF_DATA32 = 44;  // u32 (index for READ_INDEX)
    private const int OFF_BYTES = 48;  // u8[32]

    private uint _conn;
    private bool _open;

    public bool SupportsDirectory => true;
    public bool CanWrite { get; private set; }

    public bool Open()
    {
        Close();
        uint service = IOServiceGetMatchingService(0, IOServiceMatching("AppleSMC"));
        if (service == 0)
            return false;
        int rc = IOServiceOpen(service, MachTaskSelf(), 0, out _conn);
        IOObjectRelease(service);
        if (rc != 0 || _conn == 0)
            return false;
        _open = true;
        // A privileged connection can write fan keys; probe cheaply by trying to
        // set the CPU fan's own mode to its current value would be intrusive, so
        // just treat root as the write gate (writes fail cleanly otherwise).
        CanWrite = geteuid() == 0;
        return true;
    }

    public void Close()
    {
        if (_conn != 0)
            IOServiceClose(_conn);
        _conn = 0;
        _open = false;
    }

    public void Dispose() => Close();

    // ---- one SMC transaction --------------------------------------------

    private bool Call(byte[] input, byte[] output)
    {
        if (!_open)
            return false;
        Array.Clear(output, 0, output.Length);
        IntPtr outSize = (IntPtr)STRUCT_SIZE;
        int rc = IOConnectCallStructMethod(_conn, KERNEL_INDEX_SMC, input,
            (IntPtr)STRUCT_SIZE, output, ref outSize);
        // KERN_SUCCESS and the SMC's own result byte must both be clean.
        return rc == 0 && output[OFF_RESULT] == 0;
    }

    private static void PutKey(byte[] buf, string key)
    {
        // FourCC packed big-endian into a u32, stored little-endian => bytes
        // reversed in memory.  Matches the C struct on a little-endian host.
        uint v = 0;
        for (int i = 0; i < 4; i++)
            v = (v << 8) | (i < key.Length ? (byte)key[i] : (byte)' ');
        BitConverter.GetBytes(v).CopyTo(buf, OFF_KEY);
    }

    private static string FourCc(uint v) =>
        new string(new[] { (char)(v >> 24), (char)((v >> 16) & 0xFF),
                           (char)((v >> 8) & 0xFF), (char)(v & 0xFF) });

    // Read a key's firmware width + type, then its raw bytes.
    private bool ReadRaw(string key, out byte[] data, out string type)
    {
        data = Array.Empty<byte>();
        type = "";
        var input = new byte[STRUCT_SIZE];
        var output = new byte[STRUCT_SIZE];

        PutKey(input, key);
        input[OFF_DATA8] = CMD_READ_KEYINFO;
        if (!Call(input, output))
            return false;
        int size = (int)BitConverter.ToUInt32(output, OFF_KEYINFO_SIZE);
        type = FourCc(BitConverter.ToUInt32(output, OFF_KEYINFO_TYPE));
        if (size is < 1 or > 32)
            return false;

        Array.Clear(input, 0, input.Length);
        PutKey(input, key);
        BitConverter.GetBytes((uint)size).CopyTo(input, OFF_KEYINFO_SIZE);
        input[OFF_DATA8] = CMD_READ_BYTES;
        if (!Call(input, output))
            return false;

        data = new byte[size];
        Array.Copy(output, OFF_BYTES, data, 0, size);
        return true;
    }

    private bool WriteRaw(string key, byte[] value)
    {
        if (!CanWrite || value.Length is < 1 or > 32)
            return false;
        var input = new byte[STRUCT_SIZE];
        var output = new byte[STRUCT_SIZE];
        PutKey(input, key);
        BitConverter.GetBytes((uint)value.Length).CopyTo(input, OFF_KEYINFO_SIZE);
        input[OFF_DATA8] = CMD_WRITE_BYTES;
        Array.Copy(value, 0, input, OFF_BYTES, value.Length);
        return Call(input, output);
    }

    // ---- ISmc ------------------------------------------------------------

    public bool GetKeyInfo(string key, out int size, out string type)
    {
        size = 0;
        if (!ReadRaw(key, out var d, out type))
            return false;
        size = d.Length;
        return true;
    }

    public bool KeyExists(string key) => GetKeyInfo(key, out _, out _);

    public bool ReadFloat(string key, out float value)
    {
        value = 0;
        if (!ReadRaw(key, out var d, out _) || d.Length < 4)
            return false;
        value = BitConverter.ToSingle(d, 0);
        return true;
    }

    public bool ReadU8(string key, out byte value)
    {
        value = 0;
        if (!ReadRaw(key, out var d, out _) || d.Length < 1)
            return false;
        value = d[0];
        return true;
    }

    // Apple SMC stores INTEGER types (ui8/ui16/ui32/si16/…) big-endian, but
    // "flt " native little-endian.  BitConverter is little-endian on ARM, so the
    // integer readers reverse the firmware bytes first; ReadFloat does not.
    // (This is exactly what smc.c / iStat do, and it makes the Mac backend hand
    // the view models the same little-endian scalars the Windows driver does.)
    private static byte[] Rev(byte[] d, int n)
    {
        var r = new byte[n];
        for (int i = 0; i < n; i++)
            r[i] = d[n - 1 - i];
        return r;
    }

    public bool ReadU16(string key, out ushort value)
    {
        value = 0;
        if (!ReadRaw(key, out var d, out _) || d.Length < 2)
            return false;
        value = BitConverter.ToUInt16(Rev(d, 2), 0);
        return true;
    }

    public bool ReadU32(string key, out uint value)
    {
        value = 0;
        if (!ReadRaw(key, out var d, out _) || d.Length < 4)
            return false;
        value = BitConverter.ToUInt32(Rev(d, 4), 0);
        return true;
    }

    public bool ReadU64(string key, out ulong value)
    {
        value = 0;
        if (!ReadRaw(key, out var d, out _) || d.Length < 8)
            return false;
        value = BitConverter.ToUInt64(Rev(d, 8), 0);
        return true;
    }

    public bool ReadS16(string key, out short value)
    {
        value = 0;
        if (!ReadRaw(key, out var d, out _) || d.Length < 2)
            return false;
        value = BitConverter.ToInt16(Rev(d, 2), 0);
        return true;
    }

    public bool ReadS32(string key, out int value)
    {
        value = 0;
        if (!ReadRaw(key, out var d, out _) || d.Length < 4)
            return false;
        value = BitConverter.ToInt32(Rev(d, 4), 0);
        return true;
    }

    public bool ReadString(string key, out string value)
    {
        value = "";
        if (!ReadRaw(key, out var d, out _))
            return false;
        value = Encoding.ASCII.GetString(d).Trim('\0', ' ');
        return value.Length > 0;
    }

    public IReadOnlyList<string> EnumerateKeys()
    {
        var keys = new List<string>();
        if (!ReadU32("#KEY", out var count) || count == 0 || count > 16384)
            return keys;
        var input = new byte[STRUCT_SIZE];
        var output = new byte[STRUCT_SIZE];
        for (uint i = 0; i < count; i++)
        {
            Array.Clear(input, 0, input.Length);
            input[OFF_DATA8] = CMD_READ_INDEX;
            BitConverter.GetBytes(i).CopyTo(input, OFF_DATA32);
            if (!Call(input, output))
                continue;
            var name = FourCc(BitConverter.ToUInt32(output, OFF_KEY)).TrimEnd('\0', ' ');
            if (name.Length == 4)
                keys.Add(name);
        }
        return keys;
    }

    public bool SetFanTarget(int fan, float rpm, out float applied)
    {
        applied = rpm;
        // Force manual mode then set the target, exactly like Mac Fan Control.
        bool ok = WriteRaw($"F{fan}Md", new byte[] { 1 });
        ok &= WriteRaw($"F{fan}Tg", BitConverter.GetBytes(rpm));
        if (ok && ReadFloat($"F{fan}Tg", out var back))
            applied = back;
        return ok;
    }

    public bool SetFanAuto(int fan) => WriteRaw($"F{fan}Md", new byte[] { 0 });

    // Charge limiting on macOS fights the OS's own battery manager; not offered.
    public bool SetChargeLimit(int percent, out int applied)
    {
        applied = 0;
        return false;
    }

    // ---- native ----------------------------------------------------------

    private static uint MachTaskSelf()
    {
        // mach_task_self() is a macro for the data symbol mach_task_self_.
        IntPtr lib = NativeLibrary.Load(LibSystem);
        IntPtr sym = NativeLibrary.GetExport(lib, "mach_task_self_");
        return (uint)Marshal.ReadInt32(sym);
    }

    [DllImport(IOKit, CharSet = CharSet.Ansi)]
    private static extern IntPtr IOServiceMatching(string name);

    [DllImport(IOKit)]
    private static extern uint IOServiceGetMatchingService(uint masterPort, IntPtr matching);

    [DllImport(IOKit)]
    private static extern int IOServiceOpen(uint service, uint owningTask, uint type, out uint connect);

    [DllImport(IOKit)]
    private static extern int IOServiceClose(uint connect);

    [DllImport(IOKit)]
    private static extern int IOObjectRelease(uint obj);

    [DllImport(IOKit)]
    private static extern int IOConnectCallStructMethod(uint connection, uint selector,
        byte[] inputStruct, IntPtr inputStructCnt, byte[] outputStruct, ref IntPtr outputStructCnt);

    [DllImport(LibSystem)]
    private static extern uint geteuid();
}
