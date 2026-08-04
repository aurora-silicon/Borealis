// SPDX-License-Identifier: MIT
//
// HOST (macOS) entry point for the read-verification gate.
//
// This build exists so the gate can be verified by EXECUTION rather than by
// inspection. It runs the identical `aurora_readgate.zig` logic against a
// synthetic disk image on disk, so the test suite can demand:
//
//   * PASS on an image built to the exact measured layout
//   * FAIL on an image where partition contents sit 8x off (the "reads land at
//     the wrong offset" hypothesis)
//   * FAIL on a corrupted GPT
//   * FAIL when the same LBA read twice returns different bytes
//   * FAIL when the two independent read paths disagree
//   * READS-OK-BUT-UNMOUNTABLE when the magics are right but a BPB declares
//     512 bytes/sector on a 4096-byte-sector disk
//
// A test that only ever sees a good image proves nothing; each negative case
// must actually make this binary fail.
//
// THE FAULT INJECTION BELOW IS COMPILED ONLY INTO THIS HOST BUILD. The shipped
// Windows binary imports `main_windows.zig`, which has no such code path, so it
// cannot fabricate or suppress a result.

const std = @import("std");
const gate = @import("aurora_readgate.zig");

extern "c" fn open(path: [*:0]const u8, flags: c_int, ...) c_int;
extern "c" fn pread(fd: c_int, buf: [*]u8, n: usize, off: i64) isize;
extern "c" fn close(fd: c_int) c_int;
extern "c" fn write(fd: c_int, buf: [*]const u8, n: usize) isize;
extern "c" fn exit(c: c_int) noreturn;

const O_RDONLY: c_int = 0;

fn emit(_: usize, bytes: []const u8) void {
    _ = write(1, bytes.ptr, bytes.len);
}

// --- fault injection (HOST BUILD ONLY) -------------------------------------

const Fault = enum {
    none,
    /// re-reading an offset already read returns different bytes -> G3 fails
    second_read_differs,
};

var fault: Fault = .none;
var unmeasured_sector: bool = false;
var survey_mode: bool = false;

const FileSrc = struct {
    fd: c_int,
    base: u64,
    name_buf: [96]u8 = undefined,
    name_len: usize = 0,
    seen: [64]u64 = [_]u64{~@as(u64, 0)} ** 64,
    seen_n: usize = 0,
};

var disk_src: FileSrc = undefined;
var part_srcs: [16]FileSrc = undefined;

fn fileRead(ctx: usize, off: u64, buf: []u8) bool {
    const s: *FileSrc = @ptrFromInt(ctx);
    const abs = s.base + off;
    var done: usize = 0;
    while (done < buf.len) {
        const n = pread(s.fd, buf.ptr + done, buf.len - done, @intCast(abs + done));
        if (n <= 0) return false;
        done += @intCast(n);
    }
    if (fault == .second_read_differs) {
        var repeat = false;
        for (s.seen[0..s.seen_n]) |o| {
            if (o == abs) repeat = true;
        }
        if (repeat) {
            buf[0] ^= 0xFF;
        } else if (s.seen_n < s.seen.len) {
            s.seen[s.seen_n] = abs;
            s.seen_n += 1;
        }
    }
    return true;
}

var out: gate.Out = undefined;
var linebuf: [512]u8 = undefined;

/// Read the sidecar that stands in for the Windows partition manager's own
/// parse of the GPT. Keeping it out of band matters: if the second path
/// derived its offsets from the same parse the gate performs, check G4 would
/// be comparing a computation with itself and could never fail.
fn loadParts(path: []const u8) void {
    var pb: [512]u8 = undefined;
    const p = std.fmt.bufPrint(&pb, "{s}.parts\x00", .{path}) catch return;
    const fd = open(@ptrCast(p.ptr), O_RDONLY);
    if (fd < 0) return;
    defer _ = close(fd);
    var data: [4096]u8 = undefined;
    const n = pread(fd, &data, data.len, 0);
    if (n <= 0) return;
    var it = std.mem.tokenizeAny(u8, data[0..@intCast(n)], "\n");
    while (it.next()) |line| {
        var f = std.mem.tokenizeAny(u8, line, " \t\r");
        const a = f.next() orelse continue;
        const b = f.next() orelse continue;
        const idx = std.fmt.parseInt(usize, a, 10) catch continue;
        const base = std.fmt.parseInt(u64, b, 10) catch continue;
        if (idx == 0 or idx >= part_srcs.len) continue;
        part_srcs[idx] = .{ .fd = disk_src.fd, .base = base };
        const nm = std.fmt.bufPrint(&part_srcs[idx].name_buf, "PartitionDevice{d}", .{idx}) catch continue;
        part_srcs[idx].name_len = nm.len;
    }
}

pub fn main() void {
    out = .{ .sink = &emit, .ctx = 0 };
    for (&part_srcs) |*p| p.name_len = 0;

    const argv = std.os.argv;
    if (argv.len < 2) {
        out.line("usage: readgate_host <image> [--fail-second-read]", .{});
        exit(64);
    }
    const path_z = argv[1];
    var i: usize = 2;
    while (i < argv.len) : (i += 1) {
        const a = std.mem.span(argv[i]);
        if (std.mem.eql(u8, a, "--fail-second-read")) fault = .second_read_differs;
        if (std.mem.eql(u8, a, "--unmeasured-sector")) unmeasured_sector = true;
        if (std.mem.eql(u8, a, "--survey")) survey_mode = true;
    }
    const path = std.mem.span(path_z);

    const fd = open(path_z, O_RDONLY);
    if (fd < 0) {
        out.line("cannot open {s}", .{path});
        exit(66);
    }
    disk_src = .{ .fd = fd, .base = 0 };
    const nm = std.fmt.bufPrint(&disk_src.name_buf, "{s}", .{path}) catch "image";
    disk_src.name_len = nm.len;

    loadParts(path);

    var ctx = gate.Ctx{
        .disk = .{
            .ctx = @intFromPtr(&disk_src),
            .readFn = &fileRead,
            .name = disk_src.name_buf[0..disk_src.name_len],
        },
    };
    ctx.logical_sector = gate.SECTOR;
    ctx.physical_sector = gate.SECTOR;
    // The host fixture supplies the sector size explicitly, which is a
    // measurement of the synthetic image rather than a default. --unmeasured
    // -sector makes it absent so the refusal path can be exercised.
    ctx.sector_measured = !unmeasured_sector;
    ctx.disk_size = 500107862016;
    // Same formula the Windows build uses, so the host tests exercise the same
    // cache-defeating read the shipped gate performs.
    ctx.scrub_lba = (ctx.disk_size / gate.SECTOR) - 1;

    var k: usize = 1;
    while (k < part_srcs.len) : (k += 1) {
        if (part_srcs[k].name_len != 0) {
            ctx.part[k] = .{
                .ctx = @intFromPtr(&part_srcs[k]),
                .readFn = &fileRead,
                .name = part_srcs[k].name_buf[0..part_srcs[k].name_len],
            };
        }
    }

    const r = if (survey_mode) gate.survey(&ctx, &out) else gate.run(&ctx, &out);
    if (survey_mode) out.line("AURORA_READGATE_END mode=SURVEY result={s} (a survey NEVER authorises a write)", .{if (r.verdict == .fail) "incomplete" else "measured"});
    _ = linebuf;
    exit(switch (r.verdict) {
        .pass => 0,
        .reads_ok_unmountable => 2,
        .fail => 1,
    });
}
