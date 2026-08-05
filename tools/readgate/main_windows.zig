// SPDX-License-Identifier: MIT
//
// Windows (WinPE, aarch64) entry point for the Aurora read-verification gate.
//
// READ-ONLY BY CONSTRUCTION: the only storage handles this program creates are
// opened with dwDesiredAccess = GENERIC_READ. There is no call to WriteFile in
// this file whose handle is a storage device -- the only WriteFile calls target
// stdout and the serial console.
//
// Two deliberate choices, both fixing bugs that have already cost this project
// a run:
//
//  1. THE PROGRAM OPENS THE LOG CHANNEL ITSELF AND REPORTS THE RESULT.
//     v12 lost its entire log because a `copy`-based probe declared the channel
//     good and the emits then used `>`, which silently writes nothing to
//     \\.\GLOBALROOT\Device\AppleSerial0. Here the probe and the emit are the
//     same CreateFileW handle and the same WriteFile call -- they cannot
//     diverge -- and the first line printed says which path was opened, or that
//     none was. Every line is flushed, so a mid-run reset cannot swallow the
//     decisive output.
//
//  2. THE DISK IS RESOLVED BY CONTENT, AND AMBIGUITY IS A FAILURE.
//     The shipped installer walked C:..Z: keeping the LAST match. This scans
//     PhysicalDrive0..7, parses each GPT, and requires EXACTLY ONE whose disk
//     GUID equals the expected one. Zero matches or two matches both abort.

const std = @import("std");
const gate = @import("aurora_readgate.zig");

const HANDLE = ?*anyopaque;
const INVALID: HANDLE = @ptrFromInt(~@as(usize, 0));

extern "kernel32" fn CreateFileW(name: [*:0]const u16, access: u32, share: u32, sa: ?*anyopaque, disp: u32, flags: u32, tmpl: HANDLE) callconv(.winapi) HANDLE;
extern "kernel32" fn ReadFile(h: HANDLE, buf: [*]u8, n: u32, got: *u32, ov: ?*anyopaque) callconv(.winapi) i32;
extern "kernel32" fn WriteFile(h: HANDLE, buf: [*]const u8, n: u32, wrote: *u32, ov: ?*anyopaque) callconv(.winapi) i32;
extern "kernel32" fn SetFilePointerEx(h: HANDLE, dist: i64, newp: ?*i64, method: u32) callconv(.winapi) i32;
extern "kernel32" fn CloseHandle(h: HANDLE) callconv(.winapi) i32;
extern "kernel32" fn GetLastError() callconv(.winapi) u32;
extern "kernel32" fn GetStdHandle(n: u32) callconv(.winapi) HANDLE;
extern "kernel32" fn DeviceIoControl(h: HANDLE, code: u32, inb: ?*const anyopaque, inl: u32, outb: ?*anyopaque, outl: u32, ret: *u32, ov: ?*anyopaque) callconv(.winapi) i32;
extern "kernel32" fn VirtualAlloc(addr: ?*anyopaque, size: usize, typ: u32, prot: u32) callconv(.winapi) ?*anyopaque;
extern "kernel32" fn FlushFileBuffers(h: HANDLE) callconv(.winapi) i32;
extern "kernel32" fn GetFileAttributesW(name: [*:0]const u16) callconv(.winapi) u32;
extern "kernel32" fn ExitProcess(c: u32) callconv(.winapi) noreturn;
extern "kernel32" fn GetCommandLineW() callconv(.winapi) [*:0]const u16;

const GENERIC_READ: u32 = 0x80000000;
const GENERIC_WRITE: u32 = 0x40000000;
const FILE_SHARE_READ: u32 = 1;
const FILE_SHARE_WRITE: u32 = 2;
const OPEN_EXISTING: u32 = 3;
const FILE_ATTRIBUTE_NORMAL: u32 = 0x80;
const FILE_FLAG_NO_BUFFERING: u32 = 0x20000000;
const FILE_FLAG_WRITE_THROUGH: u32 = 0x80000000;
const STD_OUTPUT_HANDLE: u32 = @bitCast(@as(i32, -11));
const INVALID_FILE_ATTRIBUTES: u32 = 0xffffffff;

const IOCTL_DISK_GET_DRIVE_GEOMETRY_EX: u32 = 0x000700A0;
const IOCTL_STORAGE_QUERY_PROPERTY: u32 = 0x002D1400;
const IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS: u32 = 0x00560000;

// ---------------------------------------------------------------------------
// output
// ---------------------------------------------------------------------------

var h_stdout: HANDLE = null;
var h_serial: HANDLE = null;

fn emit(_: usize, bytes: []const u8) void {
    var n: u32 = 0;
    if (h_stdout) |h| _ = WriteFile(h, bytes.ptr, @intCast(bytes.len), &n, null);
    if (h_serial) |h| {
        // Same handle, same call, every single line, flushed immediately.
        _ = WriteFile(h, bytes.ptr, @intCast(bytes.len), &n, null);
        _ = FlushFileBuffers(h);
    }
}

// ---------------------------------------------------------------------------
// UTF-16 path helper
// ---------------------------------------------------------------------------

var wbuf: [512]u16 = undefined;

fn widen(ascii: []const u8) [*:0]const u16 {
    var i: usize = 0;
    while (i < ascii.len and i < wbuf.len - 1) : (i += 1) wbuf[i] = ascii[i];
    wbuf[i] = 0;
    return @ptrCast(&wbuf);
}

// ---------------------------------------------------------------------------
// read source backed by a device handle
//
// FILE_FLAG_NO_BUFFERING is used on purpose: without it, the "read the same
// LBA twice" check could be satisfied entirely from the system cache and would
// prove nothing about the device. It requires the destination buffer to be
// sector-aligned, so reads land in one VirtualAlloc'd page-aligned scratch and
// are copied out.
// ---------------------------------------------------------------------------

var aligned: [*]u8 = undefined;

const DevSrc = struct {
    h: HANDLE,
    name_buf: [64]u8 = undefined,
    name_len: usize = 0,
};

var disk_src: DevSrc = undefined;
var part_srcs: [16]DevSrc = undefined;

fn devRead(ctx: usize, off: u64, buf: []u8) bool {
    const s: *DevSrc = @ptrFromInt(ctx);
    if (buf.len % gate.SECTOR != 0) return false;
    const signed: i64 = @bitCast(off);
    if (SetFilePointerEx(s.h, signed, null, 0) == 0) return false;
    var got: u32 = 0;
    const need: u32 = @intCast(buf.len);
    if (ReadFile(s.h, aligned, need, &got, null) == 0) return false;
    if (got != need) return false;
    @memcpy(buf, aligned[0..need]);
    return true;
}

fn openRead(path: []const u8) HANDLE {
    const h = CreateFileW(
        widen(path),
        GENERIC_READ, // READ ONLY. Never GENERIC_WRITE on storage.
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        null,
        OPEN_EXISTING,
        FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH,
        null,
    );
    if (h == INVALID) return null;
    return h;
}

fn openVolumeRead(path: []const u8) HANDLE {
    const h = CreateFileW(
        widen(path),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        null,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        null,
    );
    if (h == INVALID) return null;
    return h;
}

// ---------------------------------------------------------------------------

var scratch_hdr: [gate.SECTOR]u8 = undefined;
var scratch_ent: [128 * 128]u8 = undefined;
var out: gate.Out = undefined;

fn fmtPath(buf: []u8, comptime f: []const u8, args: anytype) []const u8 {
    return std.fmt.bufPrint(buf, f, args) catch "";
}

/// Look for a flag in the raw command line.
///
/// A full argv parser is not needed for one switch, and every line of parsing
/// here is a line that could be wrong in a binary we cannot debug on the
/// target. A UTF-16 substring search over GetCommandLineW is enough and is
/// exercised by the host build, which takes the same flag through argv.
fn hasFlag(comptime ascii: []const u8) bool {
    const cmd = GetCommandLineW();
    var i: usize = 0;
    while (cmd[i] != 0) : (i += 1) {
        var k: usize = 0;
        while (k < ascii.len and cmd[i + k] != 0 and cmd[i + k] == ascii[k]) : (k += 1) {}
        if (k == ascii.len) return true;
    }
    return false;
}

/// Read the device's real geometry into `ctx`. Shared by both modes so a
/// survey reports the same measured sector size the gate would refuse
/// without.
fn readGeometry(dh: HANDLE, ctx: *gate.Ctx) void {
    var geo: [64]u8 = [_]u8{0} ** 64;
    var ret: u32 = 0;
    if (DeviceIoControl(dh, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, null, 0, &geo, geo.len, &ret, null) != 0 and ret >= 32) {
        const measured = std.mem.readInt(u32, geo[20..24], .little);
        if (measured != 0) {
            ctx.logical_sector = measured;
            ctx.sector_measured = true;
        }
        ctx.disk_size = std.mem.readInt(u64, geo[24..32], .little);
    } else {
        // Deliberately NOT falling back to the default. See Ctx.sector_measured:
        // leaving 4096 in place would make the gate report [ OK ] for a number
        // nothing had read, and the UNMOUNTABLE verdict is a comparison against
        // exactly that number.
        out.line("WARNING: IOCTL_DISK_GET_DRIVE_GEOMETRY_EX failed (err {d}); sector size UNMEASURED", .{GetLastError()});
    }
    var q: [16]u8 = [_]u8{0} ** 16;
    std.mem.writeInt(u32, q[0..4], 6, .little); // StorageAccessAlignmentProperty
    std.mem.writeInt(u32, q[4..8], 0, .little); // PropertyStandardQuery
    var align_desc: [64]u8 = [_]u8{0} ** 64;
    if (DeviceIoControl(dh, IOCTL_STORAGE_QUERY_PROPERTY, &q, 12, &align_desc, align_desc.len, &ret, null) != 0 and ret >= 24) {
        const logical = std.mem.readInt(u32, align_desc[16..20], .little);
        const physical = std.mem.readInt(u32, align_desc[20..24], .little);
        if (logical != 0) {
            ctx.logical_sector = logical;
            ctx.sector_measured = true;
        }
        ctx.physical_sector = physical;
    }
    if (ctx.disk_size > gate.SECTOR * 2) ctx.scrub_lba = (ctx.disk_size / gate.SECTOR) - 1;
}

/// Resolve the mounted Windows volume by the disk number and byte offset that
/// already passed the full GPT/read-verification gate. This is deliberately
/// stricter than walking C:..Z: for a Windows directory: another attached
/// Windows installation must not become a recovery target.
fn locateWindowsVolume(disk_no: u32) bool {
    const expected = gate.EXPECT[gate.WINDOWS_EXPECT_INDEX];
    const expected_offset = expected.start_lba * gate.SECTOR;
    var matches: u32 = 0;
    var selected: u8 = 0;
    var letter: u8 = 'C';

    while (letter <= 'Z') : (letter += 1) {
        var volume_buf: [16]u8 = undefined;
        const volume = fmtPath(&volume_buf, "\\\\.\\{c}:", .{letter});
        const vh = openVolumeRead(volume) orelse continue;
        defer _ = CloseHandle(vh);

        // VOLUME_DISK_EXTENTS is 8-byte aligned on ARM64:
        //   u32 count; u32 pad; { u32 disk; u32 pad; i64 start; i64 len; }
        var extents: [64]u8 = [_]u8{0} ** 64;
        var returned: u32 = 0;
        if (DeviceIoControl(vh, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                null, 0, &extents, extents.len, &returned, null) == 0 or
            returned < 32)
        {
            continue;
        }
        const extent_count = std.mem.readInt(u32, extents[0..4], .little);
        const extent_disk = std.mem.readInt(u32, extents[8..12], .little);
        const extent_start = std.mem.readInt(u64, extents[16..24], .little);
        if (extent_count != 1 or extent_disk != disk_no or
            extent_start != expected_offset)
        {
            continue;
        }

        var system_buf: [96]u8 = undefined;
        const system_path = fmtPath(
            &system_buf, "{c}:\\Windows\\System32\\config\\SYSTEM", .{letter});
        const has_system =
            GetFileAttributesW(widen(system_path)) != INVALID_FILE_ATTRIBUTES;
        var loader_buf: [96]u8 = undefined;
        const loader_path = fmtPath(
            &loader_buf, "{c}:\\Windows\\System32\\winload.efi", .{letter});
        const has_loader =
            GetFileAttributesW(widen(loader_path)) != INVALID_FILE_ATTRIBUTES;
        out.line(
            "volume candidate {c}: disk={d} start=0x{x} system={d} winload={d}",
            .{ letter, extent_disk, extent_start,
               @intFromBool(has_system), @intFromBool(has_loader) });
        if (has_system and has_loader) {
            matches += 1;
            selected = letter;
        }
    }

    if (matches != 1) {
        out.line(
            "ABORT: expected exactly ONE mounted Windows volume on disk {d} at 0x{x}, found {d}",
            .{ disk_no, expected_offset, matches });
        return false;
    }
    out.line("AURORA_WINDOWS_VOLUME={c}:", .{selected});
    return true;
}

pub fn main() void {
    h_stdout = GetStdHandle(STD_OUTPUT_HANDLE);
    const survey_mode = hasFlag("--survey");
    const locate_mode = hasFlag("--locate-windows");

    // --- log channel: probe and emit are the SAME handle and the SAME call ---
    const serial_paths = [_][]const u8{
        "\\\\.\\GLOBALROOT\\Device\\AppleSerial0",
        "\\\\.\\COM1",
        "COM1",
    };
    var serial_used: []const u8 = "<none>";
    for (serial_paths) |p| {
        const h = CreateFileW(widen(p), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, null, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, null);
        if (h != INVALID) {
            h_serial = h;
            // Prove the channel with the very call the rest of the run uses.
            var n: u32 = 0;
            const probe = "AURORA_READGATE_CHANNEL_PROBE\r\n";
            if (WriteFile(h, probe.ptr, probe.len, &n, null) != 0 and n == probe.len) {
                serial_used = p;
                break;
            }
            _ = CloseHandle(h);
            h_serial = null;
        }
    }

    out = .{ .sink = &emit, .ctx = 0 };
    const mode = if (survey_mode) "SURVEY" else if (locate_mode) "GATE+LOCATE" else "GATE";
    out.line("AURORA_READGATE_BEGIN build={s} mode={s}", .{ BUILD_TAG, mode });
    out.line("log channel: {s} (probe and emits are the same handle + same WriteFile call)", .{serial_used});

    const mem = VirtualAlloc(null, 1 << 16, 0x1000 | 0x2000, 0x04) orelse {
        out.line("FATAL: VirtualAlloc for the aligned read scratch failed", .{});
        ExitProcess(1);
    };
    aligned = @ptrCast(mem);

    // --- SURVEY MODE: no pin, therefore no GUID matching --------------------
    //
    // The gate below resolves the disk by matching EXPECT_DISK_GUID and aborts
    // unless exactly one matches. Survey MUST NOT do that: its entire purpose
    // is to measure a disk whose pin is stale or absent, and after a
    // repartition the pinned GUID matches nothing at all. Routing survey
    // through the gate's resolution would have made the mode abort on exactly
    // the disk it exists for -- it would have looked like "the disk is gone".
    //
    // So survey takes every PhysicalDrive that has a readable GPT and measures
    // each one, naming the drive it is describing.
    if (survey_mode) {
        var surveyed: u32 = 0;
        var worst: u32 = 0;
        var sd: u32 = 0;
        while (sd < 8) : (sd += 1) {
            var spb: [64]u8 = undefined;
            const spath = fmtPath(&spb, "\\\\.\\PhysicalDrive{d}", .{sd});
            const sh = openRead(spath) orelse continue;
            disk_src = DevSrc{ .h = sh };
            const n = @min(spath.len, 64);
            @memcpy(disk_src.name_buf[0..n], spath[0..n]);
            disk_src.name_len = n;
            var sctx = gate.Ctx{ .disk = .{
                .ctx = @intFromPtr(&disk_src),
                .readFn = &devRead,
                .name = disk_src.name_buf[0..disk_src.name_len],
            } };
            if (!sctx.disk.read(gate.SECTOR, scratch_hdr[0..]) or
                !std.mem.eql(u8, scratch_hdr[0..8], "EFI PART"))
            {
                out.line("skip: PhysicalDrive{d} has no readable GPT", .{sd});
                _ = CloseHandle(sh);
                continue;
            }
            readGeometry(sh, &sctx);
            out.line("", .{});
            out.line(">>> SURVEY of PhysicalDrive{d}", .{sd});
            const sr = gate.survey(&sctx, &out);
            if (sr.failures != 0) worst = 1;
            surveyed += 1;
            _ = CloseHandle(sh);
        }
        if (surveyed == 0) {
            out.line("ABORT: no PhysicalDrive0..7 has a readable GPT", .{});
            worst = 1;
        }
        // NOT the word "pass". A survey applies no expected layout, so it can
        // never authorise anything, and reporting it with the same vocabulary
        // the gate uses for authorization invites exactly that misreading.
        out.line("AURORA_READGATE_END mode=SURVEY result={s} drives_measured={d} (a survey NEVER authorises a write)", .{ if (worst == 0) "measured" else "incomplete", surveyed });
        if (h_serial) |hh| _ = FlushFileBuffers(hh);
        ExitProcess(worst);
    }

    // --- resolve the disk BY CONTENT; ambiguity is a failure ----------------
    var found: i32 = -1;
    var matches: u32 = 0;
    var d: u32 = 0;
    while (d < 8) : (d += 1) {
        var pb: [64]u8 = undefined;
        const path = fmtPath(&pb, "\\\\.\\PhysicalDrive{d}", .{d});
        const h = openRead(path) orelse continue;
        var tmp = DevSrc{ .h = h };
        const src = gate.Src{ .ctx = @intFromPtr(&tmp), .readFn = &devRead, .name = "probe" };
        var guid_str: [36]u8 = undefined;
        var ok = false;
        if (src.read(gate.SECTOR, scratch_hdr[0..])) {
            if (std.mem.eql(u8, scratch_hdr[0..8], "EFI PART")) {
                gate.guidToString(scratch_hdr[56..72], &guid_str);
                ok = true;
            }
        }
        if (ok) {
            out.line("scan: PhysicalDrive{d} GPT disk GUID {s}", .{ d, guid_str });
            var same = guid_str.len == gate.EXPECT_DISK_GUID.len;
            if (same) {
                for (guid_str, gate.EXPECT_DISK_GUID) |x, y| {
                    const lx = if (x >= 'a' and x <= 'z') x - 32 else x;
                    const ly = if (y >= 'a' and y <= 'z') y - 32 else y;
                    if (lx != ly) same = false;
                }
            }
            if (same) {
                matches += 1;
                found = @intCast(d);
            }
        } else {
            out.line("scan: PhysicalDrive{d} present but has no readable GPT", .{d});
        }
        _ = CloseHandle(h);
    }

    if (matches != 1) {
        out.line("ABORT: expected exactly ONE disk with GUID {s}, found {d}. Ambiguity is a failure, not a tiebreak.", .{ gate.EXPECT_DISK_GUID, matches });
        out.line("ABORT: read verification failed -- NOTHING WRITTEN", .{});
        out.line("AURORA_READGATE_END verdict=FAIL", .{});
        ExitProcess(1);
    }

    const disk_no: u32 = @intCast(found);
    var dpb: [64]u8 = undefined;
    const dpath = fmtPath(&dpb, "\\\\.\\PhysicalDrive{d}", .{disk_no});
    const dh = openRead(dpath) orelse {
        out.line("ABORT: could not reopen {s}", .{dpath});
        ExitProcess(1);
    };
    disk_src = DevSrc{ .h = dh };
    @memcpy(disk_src.name_buf[0..dpath.len], dpath);
    disk_src.name_len = dpath.len;

    var ctx = gate.Ctx{
        .disk = .{
            .ctx = @intFromPtr(&disk_src),
            .readFn = &devRead,
            .name = disk_src.name_buf[0..disk_src.name_len],
        },
    };

    readGeometry(dh, &ctx);

    // --- second independent path: the partition device objects --------------
    // The offset here is applied by the Windows partition manager from ITS
    // parse of the GPT, not by us, which is what makes it independent.
    var pi: u32 = 1;
    while (pi < 16) : (pi += 1) {
        part_srcs[pi].name_len = 0;
        var b1: [96]u8 = undefined;
        const p1 = fmtPath(&b1, "\\\\.\\Harddisk{d}Partition{d}", .{ disk_no, pi });
        var ph = openRead(p1);
        if (ph == null) {
            var b2: [96]u8 = undefined;
            const p2 = fmtPath(&b2, "\\\\?\\GLOBALROOT\\Device\\Harddisk{d}\\Partition{d}", .{ disk_no, pi });
            ph = openRead(p2);
            if (ph != null) {
                const n2 = @min(p2.len, 64);
                @memcpy(part_srcs[pi].name_buf[0..n2], p2[0..n2]);
                part_srcs[pi].name_len = n2;
            }
        } else {
            const n1 = @min(p1.len, 64);
            @memcpy(part_srcs[pi].name_buf[0..n1], p1[0..n1]);
            part_srcs[pi].name_len = n1;
        }
        if (ph) |h| {
            part_srcs[pi].h = h;
            ctx.part[pi] = .{
                .ctx = @intFromPtr(&part_srcs[pi]),
                .readFn = &devRead,
                .name = part_srcs[pi].name_buf[0..part_srcs[pi].name_len],
            };
        }
    }

    const r = gate.run(&ctx, &out);

    var locate_ok = true;
    if (locate_mode) {
        if (r.verdict != .pass) {
            out.line("ABORT: Windows-volume location requires a PASS verdict", .{});
            locate_ok = false;
        } else {
            locate_ok = locateWindowsVolume(disk_no);
        }
    }

    const code: u32 = if (!locate_ok) 1 else switch (r.verdict) {
        .pass => 0,
        .reads_ok_unmountable => 2,
        .fail => 1,
    };
    out.line("AURORA_READGATE_END verdict={s} exit={d}", .{ @tagName(r.verdict), code });
    if (h_serial) |h| _ = FlushFileBuffers(h);
    ExitProcess(code);
}

// Written by build-readgate.sh immediately before compiling, so the tag in the
// binary cannot be a stale value copied from a previous build.
const BUILD_TAG = @import("build_tag.zig").tag;
