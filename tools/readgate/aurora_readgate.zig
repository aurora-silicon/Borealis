// SPDX-License-Identifier: MIT
//
// Aurora Silicon internal-storage READ VERIFICATION GATE.
//
// This program NEVER WRITES to the disk. Every handle it opens on storage is
// opened GENERIC_READ only. It exists to answer one question before any repair
// image is allowed to touch internal storage:
//
//     Do our reads of the internal Apple NAND SSD land where we think they do?
//
// Motivation (the v12 incident): diskpart reported the Windows NTFS partition
// and the Windows "SYSTEM" FAT ESP as RAW while the "EFI - ASAHI" FAT ESP on
// the SAME disk mounted fine. `RAW` *correlates* with "dirty/unformatted"; it
// does not *identify* it. Two FAT partitions with opposite outcomes is equally
// consistent with reads landing at wrong offsets -- and if reads are wrong,
// writes are wrong.
//
// The gate implements the four checks required by READ_VERIFY_GATE.md:
//
//   G1  Filesystem magic at LBA 0 of every GPT partition. The magic that is
//       REQUIRED is derived from the partition's GPT type GUID, not from a
//       hand-written per-index table, so a partition cannot be quietly skipped.
//       A partition whose required magic is absent is a FAILED gate.
//   G2  The GPT is parsed by this program (not taken from diskpart) and matched
//       against the independently measured layout: disk GUID, partition count,
//       per-partition type GUID, start LBA and block count.
//   G3  The same LBA is read twice, with an intervening far-away read to defeat
//       any cache that would make the check vacuous, and the two results must be
//       byte-identical.
//   G4  A known LBA is read through two independent paths -- the whole-disk
//       device at an absolute byte offset we compute ourselves, and the
//       per-partition device object at offset 0 where the offset is applied by
//       the Windows partition manager from ITS parse of the GPT. They must
//       agree byte for byte.
//
// Plus, because it is the discriminator between the two live hypotheses, the
// gate reports each filesystem's declared BPB bytes-per-sector next to the
// disk's actual logical sector size. If the magics are all present at the
// correct offsets but a BPB declares 512 on a 4096-byte-sector disk, the reads
// are correct and "RAW" is fully explained -- a different conclusion, and a
// different remedy, from "reads are wrong".
//
// Verdicts:
//   PASS                       every check passed; a write may be authorised
//   READS-OK-BUT-UNMOUNTABLE   reads verified correct, but >=1 filesystem
//                              declares a sector size the disk does not have,
//                              so Windows cannot mount it. NO WRITE.
//   FAIL                       any read check failed. NO WRITE.
//
// Only PASS authorises a write. The other two both mean NOTHING IS WRITTEN.
//
// The same source builds for two targets on purpose:
//   * aarch64-windows-gnu -- the shipped gate, reads real devices
//   * the host (macOS)    -- reads a file, so the gate logic can be verified by
//                            EXECUTION against synthetic disks: it must PASS on
//                            a good one and FAIL on each mutation.
// The fault-injection used by the host tests is compiled ONLY into the host
// build; the shipped Windows binary has no code path that can fake a result.

const std = @import("std");
const builtin = @import("builtin");

const is_windows = builtin.os.tag == .windows;

pub const SECTOR: u32 = 4096;

// ===========================================================================
// Expected layout -- measured, not assumed.
//
// Source 1: `diskpart detail partition` for partitions 1..8, read through
//           AppleNvme.sys on 2026-08-03 (byte offsets, exact).
// Source 2: the user's `diskutil list` output, read by macOS through Apple's
//           own ANS driver -- an entirely independent reader on a different OS.
//
// The two agree to four significant figures on every partition that appears in
// both (SYSTEM 272.63 MB vs 272.6 MB; EFI - ASAHI 524.288 MB vs 524.3 MB;
// Windows 199.999 GB vs 200 GB; Macintosh HD 241.42 GB vs 241.39 GB; Windows
// m1n1 2.4998 GB vs 2.5 GB). That corroboration is why this table is treated
// as ground truth rather than as one driver's opinion.
//
// All eight current entries were measured through AppleNvme and independently
// corroborated from macOS. Their starts and sizes are therefore pinned exactly;
// the small alignment gaps around the Microsoft and RecoveryOS partitions are
// intentional parts of the measured layout.
// ===========================================================================

pub const EXPECT_DISK_GUID = "F6C7D874-116F-4156-AD0B-CF6D313330FB";
pub const EXPECT_PART_COUNT: u32 = 8;

pub const FsKind = enum {
    apfs, // APFS container superblock: "NXSB" at byte 32
    fat, // FAT12/16/32
    ntfs, // "NTFS    " at byte 3
    ntfs_or_fat, // Microsoft Basic Data may legitimately be either
    none, // no filesystem BY DESIGN (Microsoft Reserved)
};

pub const TypeRule = struct {
    guid: []const u8,
    label: []const u8,
    expect: FsKind,
};

/// The filesystem a partition must carry is decided by its GPT type GUID.
/// An unrecognised type GUID is a FAILURE, not a partition to skip: a gate
/// that skips what it does not understand cannot refuse a bad disk.
pub const TYPE_RULES = [_]TypeRule{
    .{ .guid = "69646961-6700-11AA-AA11-00306543ECAC", .label = "Apple iSCPreboot (APFS)", .expect = .apfs },
    .{ .guid = "7C3457EF-0000-11AA-AA11-00306543ECAC", .label = "Apple APFS container", .expect = .apfs },
    .{ .guid = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", .label = "EFI System Partition", .expect = .fat },
    .{ .guid = "E3C9E316-0B5C-4DB8-817D-F92DF00215AE", .label = "Microsoft Reserved (MSR)", .expect = .none },
    .{ .guid = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", .label = "Microsoft Basic Data", .expect = .ntfs_or_fat },
    .{ .guid = "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC", .label = "Windows Recovery", .expect = .ntfs },
    .{ .guid = "426F6F74-0000-11AA-AA11-00306543ECAC", .label = "Apple Boot (Recovery HD)", .expect = .apfs },
    // Measured on the repartitioned disk 2026-08-03: partition 8,
    // name "RecoveryOSContainer", carrying a valid APFS NXSB superblock.
    // ASCII of the first field is "Rcvr". The gate refused it as unknown on
    // that run rather than guessing its filesystem, which is the behaviour we
    // want -- the fix is to add the measured type, not to relax the rule.
    .{ .guid = "52637672-7900-11AA-AA11-00306543ECAC", .label = "Apple RecoveryOS container (APFS)", .expect = .apfs },
    .{ .guid = "48465300-0000-11AA-AA11-00306543ECAC", .label = "Apple HFS+", .expect = .none },
};

pub const Expect = struct {
    type_guid: []const u8,
    start_lba: u64,
    blocks: u64,
    /// false => start/size are rounded values, compared with tolerance, and the
    /// report says so. Only partition 9 is inexact.
    exact: bool,
    note: []const u8,
};

pub const EXPECT = [_]Expect{
    .{ .type_guid = "69646961-6700-11AA-AA11-00306543ECAC", .start_lba = 6, .blocks = 128000, .exact = true, .note = "iBootSystemContainer" },
    .{ .type_guid = "7C3457EF-0000-11AA-AA11-00306543ECAC", .start_lba = 128006, .blocks = 70997760, .exact = true, .note = "Container" },
    .{ .type_guid = "7C3457EF-0000-11AA-AA11-00306543ECAC", .start_lba = 71125766, .blocks = 610304, .exact = true, .note = "" },
    .{ .type_guid = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", .start_lba = 71736070, .blocks = 66560, .exact = true, .note = "" },
    .{ .type_guid = "E3C9E316-0B5C-4DB8-817D-F92DF00215AE", .start_lba = 71802630, .blocks = 4096, .exact = true, .note = "" },
    .{ .type_guid = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", .start_lba = 71806976, .blocks = 48827648, .exact = true, .note = "" },
    .{ .type_guid = "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC", .start_lba = 120634624, .blocks = 192512, .exact = true, .note = "" },
    .{ .type_guid = "52637672-7900-11AA-AA11-00306543ECAC", .start_lba = 120827419, .blocks = 1310709, .exact = true, .note = "RecoveryOSContainer" },
};

/// Zero-based EXPECT entry for the offline Windows NTFS partition. Recovery
/// tooling uses its measured start LBA to bind a mounted volume back to the
/// exact GPT partition that passed this gate; a drive letter alone is never an
/// identity.
pub const WINDOWS_EXPECT_INDEX: usize = 5;

/// Retained for survey/fixture compatibility; every current pinned row is exact.
pub const INEXACT_START_TOL_BLOCKS: u64 = (1024 * 1024 * 1024) / SECTOR; // 1 GiB
pub const INEXACT_SIZE_TOL_BLOCKS: u64 = (1024 * 1024) / SECTOR; // 1 MiB

// ===========================================================================
// Read source abstraction. Both backends provide the same shape so the gate
// logic is identical on hardware and under test.
// ===========================================================================

pub const Src = struct {
    ctx: usize,
    readFn: *const fn (ctx: usize, off: u64, buf: []u8) bool,
    name: []const u8,

    pub fn read(self: Src, off: u64, buf: []u8) bool {
        return self.readFn(self.ctx, off, buf);
    }
};

// ===========================================================================
// Output. Every line goes to stdout AND, if it could be opened, to the serial
// device -- written with the same call and flushed per line, so a reset cannot
// leave the decisive lines sitting in a buffer. That is the direct fix for the
// v12 evidence loss.
// ===========================================================================

pub const Out = struct {
    sink: *const fn (ctx: usize, bytes: []const u8) void,
    ctx: usize,
    buf: [4096]u8 = undefined,

    pub fn raw(self: *Out, bytes: []const u8) void {
        self.sink(self.ctx, bytes);
    }

    pub fn line(self: *Out, comptime fmt: []const u8, args: anytype) void {
        const s = std.fmt.bufPrint(&self.buf, fmt, args) catch "…<line too long>";
        self.sink(self.ctx, s);
        self.sink(self.ctx, "\r\n");
    }
};

// ===========================================================================
// Small helpers
// ===========================================================================

fn rd16(b: []const u8, o: usize) u16 {
    return @as(u16, b[o]) | (@as(u16, b[o + 1]) << 8);
}
fn rd32(b: []const u8, o: usize) u32 {
    var v: u32 = 0;
    var i: usize = 4;
    while (i > 0) : (i -= 1) v = (v << 8) | b[o + i - 1];
    return v;
}
fn rd64(b: []const u8, o: usize) u64 {
    var v: u64 = 0;
    var i: usize = 8;
    while (i > 0) : (i -= 1) v = (v << 8) | b[o + i - 1];
    return v;
}

const HEX = "0123456789ABCDEF";

/// GPT stores a GUID with the first three fields little-endian and the last
/// two big-endian. Getting this wrong would make every type GUID mismatch, so
/// it is spelled out rather than memcpy'd.
pub fn guidToString(raw: []const u8, out: *[36]u8) void {
    const order = [_]usize{ 3, 2, 1, 0, 16, 5, 4, 16, 7, 6, 16, 8, 9, 16, 10, 11, 12, 13, 14, 15 };
    var o: usize = 0;
    for (order) |idx| {
        if (idx == 16) {
            out[o] = '-';
            o += 1;
        } else {
            out[o] = HEX[raw[idx] >> 4];
            out[o + 1] = HEX[raw[idx] & 0xf];
            o += 2;
        }
    }
}

fn eqIgnoreCase(a: []const u8, b: []const u8) bool {
    if (a.len != b.len) return false;
    for (a, b) |x, y| {
        const lx = if (x >= 'a' and x <= 'z') x - 32 else x;
        const ly = if (y >= 'a' and y <= 'z') y - 32 else y;
        if (lx != ly) return false;
    }
    return true;
}

var crc_table: [256]u32 = undefined;
var crc_ready = false;

pub fn crc32(data: []const u8) u32 {
    if (!crc_ready) {
        var i: u32 = 0;
        while (i < 256) : (i += 1) {
            var c: u32 = i;
            var k: u32 = 0;
            while (k < 8) : (k += 1) {
                c = if (c & 1 != 0) 0xEDB88320 ^ (c >> 1) else c >> 1;
            }
            crc_table[i] = c;
        }
        crc_ready = true;
    }
    var c: u32 = 0xFFFFFFFF;
    for (data) |b| c = crc_table[(c ^ b) & 0xff] ^ (c >> 8);
    return c ^ 0xFFFFFFFF;
}

// ===========================================================================
// Filesystem identification
// ===========================================================================

pub const FsId = struct {
    kind: FsKind,
    name: []const u8,
    /// BPB-declared bytes per sector, 0 when the filesystem has no BPB.
    bpb_bytes_per_sector: u32,
    identified: bool,
};

pub fn identify(sec: []const u8) FsId {
    // NTFS: OEM name "NTFS    " at byte 3.
    if (std.mem.eql(u8, sec[3..11], "NTFS    ")) {
        return .{ .kind = .ntfs, .name = "NTFS", .bpb_bytes_per_sector = rd16(sec, 11), .identified = true };
    }
    // FAT32: "FAT32   " at byte 82.
    if (sec.len >= 90 and std.mem.eql(u8, sec[82..90], "FAT32   ")) {
        return .{ .kind = .fat, .name = "FAT32", .bpb_bytes_per_sector = rd16(sec, 11), .identified = true };
    }
    // FAT12/16: "FAT12   " / "FAT16   " / "FAT     " at byte 54.
    if (sec.len >= 62) {
        if (std.mem.eql(u8, sec[54..62], "FAT12   "))
            return .{ .kind = .fat, .name = "FAT12", .bpb_bytes_per_sector = rd16(sec, 11), .identified = true };
        if (std.mem.eql(u8, sec[54..62], "FAT16   "))
            return .{ .kind = .fat, .name = "FAT16", .bpb_bytes_per_sector = rd16(sec, 11), .identified = true };
        if (std.mem.eql(u8, sec[54..62], "FAT     "))
            return .{ .kind = .fat, .name = "FAT", .bpb_bytes_per_sector = rd16(sec, 11), .identified = true };
    }
    // APFS container superblock: nx_magic 'NXSB' (0x4253584E LE) at byte 32.
    if (rd32(sec, 32) == 0x4253584E) {
        return .{ .kind = .apfs, .name = "APFS(NXSB)", .bpb_bytes_per_sector = 0, .identified = true };
    }
    return .{ .kind = .none, .name = "UNIDENTIFIED", .bpb_bytes_per_sector = 0, .identified = false };
}

fn allZero(b: []const u8) bool {
    for (b) |x| if (x != 0) return false;
    return true;
}

// ===========================================================================
// GPT
// ===========================================================================

pub const Part = struct {
    index: u32,
    type_guid: [36]u8,
    uniq_guid: [36]u8,
    first_lba: u64,
    last_lba: u64,
    attrs: u64,
    name: [72]u8,
    name_len: usize,
};

pub const Gpt = struct {
    ok: bool = false,
    why: []const u8 = "",
    disk_guid: [36]u8 = undefined,
    my_lba: u64 = 0,
    alt_lba: u64 = 0,
    first_usable: u64 = 0,
    last_usable: u64 = 0,
    entry_lba: u64 = 0,
    num_entries: u32 = 0,
    entry_size: u32 = 0,
    header_crc_ok: bool = false,
    entries_crc_ok: bool = false,
    count: u32 = 0,
    parts: [128]Part = undefined,
};

/// Parse a GPT header sector plus its entry array. `hdr` is the raw sector at
/// header_lba. `entries` is the raw entry array already read from disk.
pub fn parseGptHeader(hdr: []const u8, g: *Gpt) bool {
    if (!std.mem.eql(u8, hdr[0..8], "EFI PART")) {
        g.why = "GPT signature 'EFI PART' absent";
        return false;
    }
    const hdr_size = rd32(hdr, 12);
    // A GPT header is 92 bytes; the spec caps it at one logical block. The
    // upper bound here is the size of `tmp` below -- without it a hostile or
    // corrupt header_size would overflow the CRC scratch buffer.
    if (hdr_size < 92 or hdr_size > 512 or hdr_size > hdr.len) {
        g.why = "GPT header size out of range";
        return false;
    }
    const stored = rd32(hdr, 16);
    var tmp: [512]u8 = undefined;
    @memcpy(tmp[0..hdr_size], hdr[0..hdr_size]);
    @memset(tmp[16..20], 0);
    g.header_crc_ok = crc32(tmp[0..hdr_size]) == stored;

    g.my_lba = rd64(hdr, 24);
    g.alt_lba = rd64(hdr, 32);
    g.first_usable = rd64(hdr, 40);
    g.last_usable = rd64(hdr, 48);
    guidToString(hdr[56..72], &g.disk_guid);
    g.entry_lba = rd64(hdr, 72);
    g.num_entries = rd32(hdr, 80);
    g.entry_size = rd32(hdr, 84);
    return true;
}

pub fn parseGptEntries(hdr: []const u8, entries: []const u8, g: *Gpt) void {
    const esz: usize = g.entry_size;
    const want: usize = @as(usize, g.num_entries) * esz;
    if (esz < 128 or want == 0 or want > entries.len) {
        g.entries_crc_ok = false;
        g.count = 0;
        g.ok = false;
        g.why = "GPT entry array geometry out of range";
        return;
    }
    g.entries_crc_ok = crc32(entries[0..want]) == rd32(hdr, 88);
    g.count = 0;
    var i: usize = 0;
    while (i < g.num_entries and g.count < 128) : (i += 1) {
        const e = entries[i * esz ..][0..esz];
        if (allZero(e[0..16])) continue;
        var p: Part = undefined;
        p.index = @intCast(i + 1);
        guidToString(e[0..16], &p.type_guid);
        guidToString(e[16..32], &p.uniq_guid);
        p.first_lba = rd64(e, 32);
        p.last_lba = rd64(e, 40);
        p.attrs = rd64(e, 48);
        // UTF-16LE name -> ASCII, non-ASCII replaced with '?'.
        var n: usize = 0;
        var k: usize = 0;
        while (k < 36 and 56 + k * 2 + 1 < esz) : (k += 1) {
            const c = rd16(e, 56 + k * 2);
            if (c == 0) break;
            p.name[n] = if (c < 0x80) @intCast(c) else '?';
            n += 1;
        }
        p.name_len = n;
        g.parts[g.count] = p;
        g.count += 1;
    }
    g.ok = true;
}

// ===========================================================================
// The gate itself
// ===========================================================================

pub const Verdict = enum { pass, reads_ok_unmountable, fail };

pub const GateResult = struct {
    verdict: Verdict = .pass,
    failures: u32 = 0,
    unmountable: u32 = 0,
};

fn note(r: *GateResult, o: *Out, ok: bool, comptime tag: []const u8, comptime fmt: []const u8, args: anytype) void {
    if (ok) {
        o.line("  [ OK ] " ++ tag ++ " " ++ fmt, args);
    } else {
        o.line("  [FAIL] " ++ tag ++ " " ++ fmt, args);
        r.failures += 1;
    }
}

pub const Ctx = struct {
    /// whole-disk source (path A of G4)
    disk: Src,
    /// per-partition sources indexed 1..count (path B of G4); a null readFn
    /// means the partition device could not be opened, which is a failure.
    part: [16]?Src = [_]?Src{null} ** 16,
    logical_sector: u32 = SECTOR,
    /// Whether `logical_sector` was READ FROM THE DEVICE rather than left at
    /// its default. Without this flag the default is a claim about the world:
    /// a failed geometry IOCTL left 4096 in place, the sector-size check then
    /// printed [ OK ] for a value nothing had measured, and the entire
    /// READS-OK-BUT-UNMOUNTABLE verdict -- which is a comparison against this
    /// number -- would have rested on a guess. "Could not determine" must
    /// never resolve to "fine".
    sector_measured: bool = false,
    physical_sector: u32 = 0,
    disk_size: u64 = 0,
    /// far-away LBA used to defeat caching between the two reads of G3
    scrub_lba: u64 = 1,
};

var sec_a: [SECTOR]u8 = undefined;
var sec_b: [SECTOR]u8 = undefined;
var sec_c: [SECTOR]u8 = undefined;
var scrub: [SECTOR]u8 = undefined;
var hdr_pri: [SECTOR]u8 = undefined;
var hdr_bak: [SECTOR]u8 = undefined;
var ent_pri: [128 * 128]u8 = undefined;
var ent_bak: [128 * 128]u8 = undefined;

fn hexdump(o: *Out, label: []const u8, b: []const u8, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 32) {
        var lb: [128]u8 = undefined;
        var p: usize = 0;
        var k: usize = 0;
        while (k < 32 and i + k < n) : (k += 1) {
            lb[p] = HEX[b[i + k] >> 4];
            lb[p + 1] = HEX[b[i + k] & 0xf];
            p += 2;
        }
        var ab: [40]u8 = undefined;
        var ap: usize = 0;
        k = 0;
        while (k < 32 and i + k < n) : (k += 1) {
            const c = b[i + k];
            ab[ap] = if (c >= 0x20 and c < 0x7f) c else '.';
            ap += 1;
        }
        o.line("    {s} +{d:0>3} {s}  |{s}|", .{ label, i, lb[0..p], ab[0..ap] });
    }
}

/// SURVEY: measure a disk we have no pin for, and emit the pin.
///
/// This is the first hardware action after the user repartitions. It compares
/// against NOTHING -- it cannot, because the whole point is that the expected
/// table no longer describes the disk. It is strictly read-only, like the gate.
///
/// It prints two things: a human-readable dump of every partition, and a
/// paste-ready Zig literal for EXPECT. The second matters more than it looks.
/// The current table was transcribed by hand from diskpart output, and a
/// hand-copied 11-digit LBA is a defect waiting to happen -- one that would
/// present as "the disk changed" rather than as "I typed it wrong". Emitting
/// the literal from the same bytes the gate reads removes the transcription
/// step entirely.
pub fn survey(ctx: *Ctx, o: *Out) GateResult {
    var r = GateResult{};
    o.line("=== AURORA READ GATE -- SURVEY (measure, do not judge) ===", .{});
    o.line("THIS PROGRAM NEVER WRITES. All storage handles are read-only.", .{});
    o.line("No expected layout is applied. This mode exists to MEASURE a disk", .{});
    o.line("whose pin is stale or absent, and to emit a new pin from what it reads.", .{});
    o.line("disk source      : {s}", .{ctx.disk.name});
    if (ctx.sector_measured) {
        o.line("logical sector   : {d} (MEASURED)", .{ctx.logical_sector});
    } else {
        o.line("logical sector   : UNMEASURED -- byte offsets below are LBA x {d} using the", .{SECTOR});
        o.line("                   assumed constant. The LBA columns are exact regardless;", .{});
        o.line("                   trust those and re-pin from them, not from the bytes.", .{});
    }
    o.line("physical sector  : {d}", .{ctx.physical_sector});
    o.line("disk size bytes  : {d}", .{ctx.disk_size});

    if (!ctx.disk.read(1 * @as(u64, SECTOR), hdr_pri[0..])) {
        o.line("  [FAIL] SURVEY could not read the GPT header at LBA 1", .{});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }
    var g = Gpt{};
    if (!parseGptHeader(hdr_pri[0..], &g)) {
        o.line("  [FAIL] SURVEY {s}", .{g.why});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }
    const ent_bytes = g.num_entries * g.entry_size;
    if (ent_bytes == 0 or ent_bytes > ent_pri.len or
        !ctx.disk.read(g.entry_lba * @as(u64, SECTOR), ent_pri[0..ent_bytes]))
    {
        o.line("  [FAIL] SURVEY could not read the GPT entry array", .{});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }
    parseGptEntries(hdr_pri[0..], ent_pri[0..ent_bytes], &g);
    if (!g.ok) {
        o.line("  [FAIL] SURVEY {s}", .{g.why});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }

    o.line("", .{});
    o.line("disk GUID   : {s}", .{g.disk_guid});
    o.line("header CRC  : {s}", .{if (g.header_crc_ok) "valid" else "INVALID"});
    o.line("entries CRC : {s}", .{if (g.entries_crc_ok) "valid" else "INVALID"});
    o.line("usable LBA  : {d} .. {d}   first-usable {d} implies {d}-byte sectors", .{ g.first_usable, g.last_usable, g.first_usable, @as(u32, if (g.first_usable == 6) 4096 else 512) });
    o.line("partitions  : {d}", .{g.count});

    var i: u32 = 0;
    while (i < g.count) : (i += 1) {
        const p = g.parts[i];
        const blocks = if (p.last_lba >= p.first_lba) p.last_lba - p.first_lba + 1 else 0;
        o.line("", .{});
        o.line("PARTITION {d}  name='{s}'", .{ p.index, p.name[0..p.name_len] });
        o.line("  type   {s}", .{p.type_guid});
        o.line("  uniq   {s}", .{p.uniq_guid});
        o.line("  lba    {d} .. {d}   blocks {d}   bytes {d}   offset {d}", .{ p.first_lba, p.last_lba, blocks, blocks * SECTOR, p.first_lba * @as(u64, SECTOR) });
        o.line("  attrs  0x{x}", .{p.attrs});
        if (!ctx.disk.read(p.first_lba * @as(u64, SECTOR), sec_a[0..])) {
            o.line("  [FAIL] could not read LBA 0 of this partition", .{});
            r.failures += 1;
            continue;
        }
        const fs = identify(sec_a[0..]);
        o.line("  fs     {s}", .{fs.name});
        if (fs.bpb_bytes_per_sector != 0) {
            // The number the whole mountability question turns on.
            o.line("  BPB bytes/sector   {d}", .{fs.bpb_bytes_per_sector});
            o.line("  BPB sec/cluster    {d}", .{sec_a[13]});
            o.line("  BPB reserved       {d}", .{rd16(sec_a[0..], 14)});
            if (ctx.sector_measured and fs.bpb_bytes_per_sector != ctx.logical_sector) {
                o.line("  NOTE: this filesystem declares {d} bytes/sector on a {d}-byte-sector disk", .{ fs.bpb_bytes_per_sector, ctx.logical_sector });
            }
        }
        hexdump(o, "S", sec_a[0..], 96);
    }

    // ---- the pin, emitted from the bytes just read ------------------------
    o.line("", .{});
    o.line("=== PASTE-READY PIN (regenerated from measurement) ===", .{});
    o.line("pub const EXPECT_DISK_GUID = \"{s}\";", .{g.disk_guid});
    o.line("pub const EXPECT_PART_COUNT: u32 = {d};", .{g.count});
    o.line("pub const EXPECT = [_]Expect{{", .{});
    i = 0;
    while (i < g.count) : (i += 1) {
        const p = g.parts[i];
        const blocks = if (p.last_lba >= p.first_lba) p.last_lba - p.first_lba + 1 else 0;
        o.line("    .{{ .type_guid = \"{s}\", .start_lba = {d}, .blocks = {d}, .exact = true, .note = \"{s}\" }},", .{ p.type_guid, p.first_lba, blocks, p.name[0..p.name_len] });
    }
    o.line("}};", .{});
    o.line("=== AURORA READ GATE SURVEY END ===", .{});
    r.verdict = if (r.failures != 0) .fail else .pass;
    return r;
}

pub fn run(ctx: *Ctx, o: *Out) GateResult {
    var r = GateResult{};

    o.line("=== AURORA READ-VERIFICATION GATE ===", .{});
    o.line("THIS PROGRAM NEVER WRITES. All storage handles are read-only.", .{});
    o.line("disk source      : {s}", .{ctx.disk.name});
    o.line("logical sector   : {d}", .{ctx.logical_sector});
    o.line("physical sector  : {d}", .{ctx.physical_sector});
    o.line("disk size bytes  : {d}", .{ctx.disk_size});

    if (!ctx.sector_measured) {
        o.line("  [FAIL] SECTOR-MEASURED the device's logical sector size was NEVER READ. Every", .{});
        o.line("         offset in this report is LBA x sector size, and the BPB comparison that", .{});
        o.line("         produces the UNMOUNTABLE verdict compares against it. Reporting on an", .{});
        o.line("         assumed {d} would be inventing the one number everything else rests on.", .{SECTOR});
        r.failures += 1;
    } else if (ctx.logical_sector != SECTOR) {
        o.line("  [FAIL] SECTOR the measured GPT layout only makes sense at {d}-byte sectors; device reports {d}", .{ SECTOR, ctx.logical_sector });
        r.failures += 1;
    } else {
        o.line("  [ OK ] SECTOR device logical sector size MEASURED as {d}, as the layout requires", .{SECTOR});
    }

    // ---- G2a: primary GPT ------------------------------------------------
    o.line("--- G2 GPT (parsed by this program, not taken from diskpart) ---", .{});
    if (!ctx.disk.read(1 * @as(u64, SECTOR), hdr_pri[0..])) {
        o.line("  [FAIL] GPT could not read primary GPT header at LBA 1", .{});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }
    var g = Gpt{};
    if (!parseGptHeader(hdr_pri[0..], &g)) {
        o.line("  [FAIL] GPT {s}", .{g.why});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }
    const ent_bytes = g.num_entries * g.entry_size;
    if (ent_bytes == 0 or ent_bytes > ent_pri.len) {
        o.line("  [FAIL] GPT entry array size {d} out of range", .{ent_bytes});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }
    if (!ctx.disk.read(g.entry_lba * @as(u64, SECTOR), ent_pri[0..ent_bytes])) {
        o.line("  [FAIL] GPT could not read primary entry array at LBA {d}", .{g.entry_lba});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }
    parseGptEntries(hdr_pri[0..], ent_pri[0..ent_bytes], &g);
    if (!g.ok) {
        o.line("  [FAIL] GPT {s}", .{g.why});
        r.failures += 1;
        r.verdict = .fail;
        return r;
    }

    o.line("  disk GUID      : {s}", .{g.disk_guid});
    o.line("  my/alt LBA     : {d} / {d}", .{ g.my_lba, g.alt_lba });
    o.line("  usable LBA     : {d} .. {d}", .{ g.first_usable, g.last_usable });
    o.line("  entries        : {d} x {d} at LBA {d}", .{ g.num_entries, g.entry_size, g.entry_lba });

    note(&r, o, g.header_crc_ok, "GPT-HDR-CRC", "primary header CRC32", .{});
    note(&r, o, g.entries_crc_ok, "GPT-ENT-CRC", "primary entry array CRC32", .{});
    note(&r, o, eqIgnoreCase(g.disk_guid[0..], EXPECT_DISK_GUID), "GPT-DISK-GUID", "got {s} want {s}", .{ g.disk_guid, EXPECT_DISK_GUID });
    note(&r, o, g.count == EXPECT_PART_COUNT, "GPT-COUNT", "got {d} want {d}", .{ g.count, EXPECT_PART_COUNT });

    // ---- LAYOUT IDENTITY -------------------------------------------------
    // One question, answered once: is this the disk this gate was built for?
    //
    // Without it, a repartitioned disk produces a pile of individual START,
    // SIZE and TYPE mismatches with no line saying WHY, and the reader has to
    // infer "the table is stale" from the wreckage. Worse, that wreckage looks
    // exactly like a corrupted disk, which is the opposite diagnosis and the
    // opposite remedy.
    var identity_ok = eqIgnoreCase(g.disk_guid[0..], EXPECT_DISK_GUID) and
        g.count == EXPECT_PART_COUNT;
    var first_type_mismatch: i64 = -1;
    if (identity_ok) {
        var k: u32 = 0;
        while (k < g.count and k < EXPECT.len) : (k += 1) {
            if (!eqIgnoreCase(g.parts[k].type_guid[0..], EXPECT[k].type_guid)) {
                identity_ok = false;
                first_type_mismatch = @intCast(k);
                break;
            }
        }
    }
    if (!identity_ok) {
        o.line("  [FAIL] LAYOUT-IDENTITY this is NOT the disk this gate was built for", .{});
        o.line("         expected  disk {s}  {d} partitions", .{ EXPECT_DISK_GUID, EXPECT_PART_COUNT });
        o.line("         observed  disk {s}  {d} partitions", .{ g.disk_guid, g.count });
        if (first_type_mismatch >= 0)
            o.line("         first partition TYPE mismatch at index {d}", .{first_type_mismatch + 1});
        o.line("         The pinned layout table describes a different disk. This is a STALE", .{});
        o.line("         PIN, not necessarily a damaged disk -- the two look identical if you", .{});
        o.line("         only read the per-partition mismatches.", .{});
        o.line("         Re-run this binary with --survey to MEASURE the new layout, then", .{});
        o.line("         re-pin EXPECT from that measurement.", .{});
        o.line("         Per-partition START/SIZE/TYPE comparisons are SKIPPED below. The read", .{});
        o.line("         checks (magic, re-read, two-path) do NOT depend on the pin and still run.", .{});
        r.failures += 1;
    }

    // First usable LBA 6 is only possible when a 16 KiB entry array fits in
    // LBAs 2..5, i.e. 4096-byte sectors. This is an independent confirmation
    // of the sector size that does not rely on what the driver reports.
    note(&r, o, g.first_usable == 6, "GPT-FIRST-USABLE", "first usable LBA {d} (6 <=> 4096-byte sectors)", .{g.first_usable});

    // ---- G2b: backup GPT -- a second read at a completely different offset
    var backup_ok = false;
    if (g.alt_lba != 0 and ctx.disk.read(g.alt_lba * @as(u64, SECTOR), hdr_bak[0..])) {
        var gb = Gpt{};
        if (parseGptHeader(hdr_bak[0..], &gb)) {
            const bb = gb.num_entries * gb.entry_size;
            if (bb > 0 and bb <= ent_bak.len and ctx.disk.read(gb.entry_lba * @as(u64, SECTOR), ent_bak[0..bb])) {
                parseGptEntries(hdr_bak[0..], ent_bak[0..bb], &gb);
                backup_ok = gb.header_crc_ok and gb.entries_crc_ok and
                    bb == ent_bytes and std.mem.eql(u8, ent_pri[0..ent_bytes], ent_bak[0..bb]);
            }
        }
    }
    note(&r, o, backup_ok, "GPT-BACKUP", "backup GPT at LBA {d} valid and byte-identical to primary", .{g.alt_lba});

    // ---- per-partition ---------------------------------------------------
    o.line("--- G1/G2/G3/G4 per partition ---", .{});
    var i: u32 = 0;
    while (i < g.count) : (i += 1) {
        const p = g.parts[i];
        const blocks = if (p.last_lba >= p.first_lba) p.last_lba - p.first_lba + 1 else 0;
        const off = p.first_lba * @as(u64, SECTOR);

        o.line("", .{});
        o.line("PARTITION {d}  name='{s}'", .{ p.index, p.name[0..p.name_len] });
        o.line("  type  {s}", .{p.type_guid});
        o.line("  uniq  {s}", .{p.uniq_guid});
        o.line("  lba   {d} .. {d}  ({d} blocks, {d} bytes, offset {d})", .{ p.first_lba, p.last_lba, blocks, blocks * SECTOR, off });

        // --- G2: match against the measured layout.
        // Skipped entirely when the layout identity already failed: comparing
        // partition 5 of THIS disk against partition 5 of a DIFFERENT one
        // produces mismatches that are true but meaningless.
        if (!identity_ok) {
            o.line("  [skip] P{d} layout comparison -- see LAYOUT-IDENTITY above", .{p.index});
        } else if (i < EXPECT.len) {
            const x = EXPECT[i];
            note(&r, o, eqIgnoreCase(p.type_guid[0..], x.type_guid), "P{d}-TYPE", "want {s} ({s})", .{ p.index, x.type_guid, x.note });
            if (x.exact) {
                note(&r, o, p.first_lba == x.start_lba, "P{d}-START", "got {d} want {d}", .{ p.index, p.first_lba, x.start_lba });
                note(&r, o, blocks == x.blocks, "P{d}-SIZE", "got {d} want {d} blocks", .{ p.index, blocks, x.blocks });
            } else {
                const ds = if (p.first_lba > x.start_lba) p.first_lba - x.start_lba else x.start_lba - p.first_lba;
                const db = if (blocks > x.blocks) blocks - x.blocks else x.blocks - blocks;
                note(&r, o, ds <= INEXACT_START_TOL_BLOCKS, "P{d}-START~", "got {d} want {d}+-{d} (ROUNDED SOURCE)", .{ p.index, p.first_lba, x.start_lba, INEXACT_START_TOL_BLOCKS });
                note(&r, o, db <= INEXACT_SIZE_TOL_BLOCKS, "P{d}-SIZE~", "got {d} want {d}+-{d} blocks (ROUNDED SOURCE)", .{ p.index, blocks, x.blocks, INEXACT_SIZE_TOL_BLOCKS });
            }
        } else {
            o.line("  [FAIL] P{d}-EXTRA partition beyond the {d} in the measured layout", .{ p.index, EXPECT.len });
            r.failures += 1;
        }

        // --- required filesystem, derived from the type GUID
        var rule: ?TypeRule = null;
        for (TYPE_RULES) |tr| {
            if (eqIgnoreCase(p.type_guid[0..], tr.guid)) rule = tr;
        }
        if (rule == null) {
            o.line("  [FAIL] P{d}-TYPE-UNKNOWN type GUID is not in the known set; refusing to guess its filesystem", .{p.index});
            r.failures += 1;
        }

        // --- read LBA 0 through path A (whole disk, offset computed by us)
        if (!ctx.disk.read(off, sec_a[0..])) {
            o.line("  [FAIL] P{d}-READ-A whole-disk read at offset {d} failed", .{ p.index, off });
            r.failures += 1;
            continue;
        }
        hexdump(o, "A", sec_a[0..], 128);

        // --- G3: same LBA twice, with an intervening far read so a cache
        //         cannot make this vacuous
        _ = ctx.disk.read(ctx.scrub_lba * @as(u64, SECTOR), scrub[0..]);
        const re_ok = ctx.disk.read(off, sec_b[0..]);
        note(&r, o, re_ok and std.mem.eql(u8, sec_a[0..], sec_b[0..]), "P{d}-G3-REREAD", "same LBA read twice is byte-identical", .{p.index});

        // --- G4: path B, the partition device object, offset applied by the
        //         Windows partition manager from its own GPT parse
        const idx: usize = @intCast(p.index);
        if (idx < ctx.part.len) {
            if (ctx.part[idx]) |ps| {
                const b_ok = ps.read(0, sec_c[0..]);
                const agree = b_ok and std.mem.eql(u8, sec_a[0..], sec_c[0..]);
                note(&r, o, agree, "P{d}-G4-PATHS", "whole-disk@{d} == {s}@0", .{ p.index, off, ps.name });
                if (b_ok and !agree) hexdump(o, "B", sec_c[0..], 128);
            } else {
                o.line("  [FAIL] P{d}-G4-PATHS second independent path unavailable (partition device did not open)", .{p.index});
                r.failures += 1;
            }
        } else {
            // Without this branch a partition at index >= ctx.part.len had its
            // two-path check SILENTLY skipped: no [FAIL], no [skip], no line at
            // all. The inner branch was careful to log and count; the outer one
            // just fell off the end. "The check did not run" and "the check
            // passed" produced identical output, which is the defect this whole
            // gate exists to refuse.
            o.line("  [FAIL] P{d}-G4-PATHS partition index {d} is beyond this build's per-partition source table ({d} slots); the two-path check was NOT performed", .{ p.index, p.index, ctx.part.len });
            r.failures += 1;
        }

        // --- G1: filesystem magic
        const fs = identify(sec_a[0..]);
        o.line("  fs detected   : {s}", .{fs.name});
        if (fs.bpb_bytes_per_sector != 0) {
            o.line("  BPB bytes/sec : {d}   (disk logical sector = {d})", .{ fs.bpb_bytes_per_sector, ctx.logical_sector });
            o.line("  BPB spc/resvd : {d} / {d}", .{ sec_a[13], rd16(sec_a[0..], 14) });
        }

        if (rule) |tr| {
            switch (tr.expect) {
                .none => {
                    // MSR carries no filesystem BY DESIGN. This is still a
                    // check, not a skip: it must NOT look like a filesystem.
                    note(&r, o, !fs.identified, "P{d}-G1-MAGIC", "{s}: no filesystem expected, and none found", .{ p.index, tr.label });
                },
                .apfs => note(&r, o, fs.kind == .apfs, "P{d}-G1-MAGIC", "{s}: require APFS NXSB, got {s}", .{ p.index, tr.label, fs.name }),
                .fat => note(&r, o, fs.kind == .fat, "P{d}-G1-MAGIC", "{s}: require FAT, got {s}", .{ p.index, tr.label, fs.name }),
                .ntfs => note(&r, o, fs.kind == .ntfs, "P{d}-G1-MAGIC", "{s}: require NTFS, got {s}", .{ p.index, tr.label, fs.name }),
                .ntfs_or_fat => note(&r, o, fs.kind == .ntfs or fs.kind == .fat, "P{d}-G1-MAGIC", "{s}: require NTFS or FAT, got {s}", .{ p.index, tr.label, fs.name }),
            }
            // The discriminator. Reported separately from the magic check
            // because it means something completely different: the read landed
            // correctly and the filesystem itself is the problem.
            if (fs.identified and fs.bpb_bytes_per_sector != 0 and fs.bpb_bytes_per_sector != ctx.logical_sector) {
                o.line("  [UNMT] P{d}-BPB-SECTOR {s} declares {d} bytes/sector on a {d}-byte-sector disk -- reads are CORRECT, Windows cannot mount it", .{ p.index, fs.name, fs.bpb_bytes_per_sector, ctx.logical_sector });
                r.unmountable += 1;
            }
        }
    }

    o.line("", .{});
    o.line("=== SUMMARY ===", .{});
    o.line("failures      : {d}", .{r.failures});
    o.line("unmountable   : {d}", .{r.unmountable});
    if (r.failures != 0) {
        r.verdict = .fail;
        o.line("VERDICT: FAIL -- read verification failed. NOTHING MAY BE WRITTEN.", .{});
    } else if (r.unmountable != 0) {
        r.verdict = .reads_ok_unmountable;
        o.line("VERDICT: READS-OK-BUT-UNMOUNTABLE -- every read verified correct, but at", .{});
        o.line("least one filesystem declares a sector size this disk does not have, so", .{});
        o.line("Windows cannot mount it. This is an IDENTIFIED condition, not a skipped", .{});
        o.line("one, and it still means NOTHING MAY BE WRITTEN by the current plan.", .{});
    } else {
        r.verdict = .pass;
        o.line("VERDICT: PASS -- reads verified. A write may be authorised.", .{});
    }
    o.line("=== AURORA READ-VERIFICATION GATE END ===", .{});
    return r;
}
