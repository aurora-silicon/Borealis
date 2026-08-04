#!/usr/bin/env python3
"""Prove the gate's test suite has teeth.

A suite that passes on the first run and has never been seen to fail is not
evidence. This deliberately breaks one check in the gate at a time, rebuilds,
and REQUIRES the suite to fail -- and to fail on the specific case that check
is supposed to protect. If a mutation slips through, that check is untested and
the report says so instead of quietly reading green.

This is the same discipline as compiling a new test against the pre-change
source and requiring it to fail, applied to code that has no pre-change source
because it is new.
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ZIG = os.environ.get("ZIG", "/opt/homebrew/bin/zig")

# (name, file, find, replace, case that must break)
MUTATIONS = [
    (
        "G3 re-read comparison always true",
        "aurora_readgate.zig",
        # Drop only the byte comparison, keeping `re_ok` referenced. Replacing
        # the whole condition with `true` makes the mutant fail to compile on
        # an unused local, which would look like a killed mutation without
        # having tested anything.
        'note(&r, o, re_ok and std.mem.eql(u8, sec_a[0..], sec_b[0..]), "P{d}-G3-REREAD"',
        'note(&r, o, re_ok, "P{d}-G3-REREAD"',
        "reread",
    ),
    (
        "G4 two-path comparison always true",
        "aurora_readgate.zig",
        'note(&r, o, agree, "P{d}-G4-PATHS"',
        'note(&r, o, true, "P{d}-G4-PATHS"',
        "pathshift",
    ),
    (
        "a missing second path is tolerated instead of failing",
        "aurora_readgate.zig",
        '''o.line("  [FAIL] P{d}-G4-PATHS second independent path unavailable (partition device did not open)", .{p.index});
                r.failures += 1;''',
        'o.line("  [note] P{d}-G4-PATHS second path unavailable", .{p.index});',
        "pathmissing",
    ),
    (
        # Targeted at one arm. Forcing identify() itself to always succeed
        # breaks 'good' too (an ESP would be reported as APFS), so the suite
        # would fail for a reason unrelated to wrong-offset reads.
        "the FAT magic requirement is not enforced",
        "aurora_readgate.zig",
        '.fat => note(&r, o, fs.kind == .fat, "P{d}-G1-MAGIC"',
        '.fat => note(&r, o, true, "P{d}-G1-MAGIC"',
        "off8x",
    ),
    (
        "the NTFS magic requirement is not enforced",
        "aurora_readgate.zig",
        '.ntfs => note(&r, o, fs.kind == .ntfs, "P{d}-G1-MAGIC"',
        '.ntfs => note(&r, o, true, "P{d}-G1-MAGIC"',
        "off8x",
    ),
    (
        "the APFS magic requirement is not enforced",
        "aurora_readgate.zig",
        '.apfs => note(&r, o, fs.kind == .apfs, "P{d}-G1-MAGIC"',
        '.apfs => note(&r, o, true, "P{d}-G1-MAGIC"',
        "off8x",
    ),
    (
        "the NTFS-or-FAT requirement on the Windows partition is not enforced",
        "aurora_readgate.zig",
        '.ntfs_or_fat => note(&r, o, fs.kind == .ntfs or fs.kind == .fat, "P{d}-G1-MAGIC"',
        '.ntfs_or_fat => note(&r, o, true, "P{d}-G1-MAGIC"',
        "off8x",
    ),
    (
        "an unrecognised partition type is skipped rather than failed",
        "aurora_readgate.zig",
        '''o.line("  [FAIL] P{d}-TYPE-UNKNOWN type GUID is not in the known set; refusing to guess its filesystem", .{p.index});
            r.failures += 1;''',
        'o.line("  [note] P{d}-TYPE-UNKNOWN skipped", .{p.index});',
        "unknowntype",
    ),
    (
        "partition count is not checked",
        "aurora_readgate.zig",
        'note(&r, o, g.count == EXPECT_PART_COUNT, "GPT-COUNT"',
        'note(&r, o, true, "GPT-COUNT"',
        "extrapart",
    ),
    (
        "GPT entry-array CRC is not checked",
        "aurora_readgate.zig",
        'note(&r, o, g.entries_crc_ok, "GPT-ENT-CRC"',
        'note(&r, o, true, "GPT-ENT-CRC"',
        "badgpt",
    ),
    (
        "partition start LBA is not checked",
        "aurora_readgate.zig",
        'note(&r, o, p.first_lba == x.start_lba, "P{d}-START"',
        'note(&r, o, true, "P{d}-START"',
        "wrongstart",
    ),
    (
        "a BPB sector-size mismatch is not reported",
        "aurora_readgate.zig",
        'if (fs.identified and fs.bpb_bytes_per_sector != 0 and fs.bpb_bytes_per_sector != ctx.logical_sector) {',
        'if (false) {',
        "bpb512",
    ),
    (
        "an unmeasured sector size falls back to the default",
        "aurora_readgate.zig",
        "    if (!ctx.sector_measured) {",
        "    if (false) {",
        "unmeasured sector size must refuse, not assume the default",
    ),
    (
        "layout identity always passes (a stale pin goes unnoticed)",
        "aurora_readgate.zig",
        "    if (!identity_ok) {\n        o.line(\"  [FAIL] LAYOUT-IDENTITY",
        "    if (false) {\n        o.line(\"  [FAIL] LAYOUT-IDENTITY",
        "repartitioned disk",
    ),
    (
        "per-partition layout mismatches are not suppressed on a stale pin",
        "aurora_readgate.zig",
        "        if (!identity_ok) {\n            o.line(\"  [skip] P{d} layout comparison",
        "        if (false) {\n            o.line(\"  [skip] P{d} layout comparison",
        "repartitioned disk",
    ),
    (
        "a partition beyond the source table is silently skipped again",
        "aurora_readgate.zig",
        '            o.line("  [FAIL] P{d}-G4-PATHS partition index {d} is beyond',
        '            if (false) o.line("  [FAIL] P{d}-G4-PATHS partition index {d} is beyond',
        "a partition beyond the source table is FAILED, never silently skipped",
    ),
    (
        "the MSR 'no filesystem expected' branch accepts anything",
        "aurora_readgate.zig",
        'note(&r, o, !fs.identified, "P{d}-G1-MAGIC", "{s}: no filesystem expected, and none found"',
        'note(&r, o, true, "P{d}-G1-MAGIC", "{s}: no filesystem expected, and none found"',
        "msrfs",
    ),
]


def build(srcdir: str, out: str) -> bool:
    r = subprocess.run(
        [ZIG, "build-exe", os.path.join(srcdir, "main_host.zig"),
         "-lc", "-O", "ReleaseSafe", f"-femit-bin={out}"],
        capture_output=True, text=True, cwd=srcdir)
    if r.returncode != 0:
        print("        build failed:", r.stderr.strip().splitlines()[:4])
        return False
    return True


def run_suite(binary: str):
    env = dict(os.environ)
    env["AURORA_READGATE_BIN"] = binary
    env["AURORA_READGATE_IMAGES"] = os.path.join(HERE, "images")
    r = subprocess.run([sys.executable, os.path.join(HERE, "run-tests.py")],
                       capture_output=True, text=True, env=env)
    broken = set()
    for line in r.stdout.splitlines():
        if line.startswith("FAIL  "):
            broken.add(line[6:].split(" -- ")[0].strip())
    return r.returncode, broken, r.stdout


def main() -> int:
    # Baseline: the unmutated gate must pass everything, otherwise a mutation
    # "breaking" a case would prove nothing.
    with tempfile.TemporaryDirectory() as td:
        base = os.path.join(td, "base")
        os.makedirs(base)
        for f in ("aurora_readgate.zig", "main_host.zig"):
            shutil.copy(os.path.join(ROOT, f), base)
        binary = os.path.join(td, "base_gate")
        if not build(base, binary):
            print("BASELINE BUILD FAILED")
            return 2
        code, broken, _ = run_suite(binary)
        if code != 0:
            print("BASELINE SUITE DOES NOT PASS -- mutation results would be meaningless")
            print(sorted(broken))
            return 2
        print("baseline: 11/11 pass\n")

    survived = 0
    for name, fname, find, repl, expect_case in MUTATIONS:
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "src")
            os.makedirs(src)
            for f in ("aurora_readgate.zig", "main_host.zig"):
                shutil.copy(os.path.join(ROOT, f), src)
            path = os.path.join(src, fname)
            text = open(path).read()
            if text.count(find) != 1:
                print(f"SKIP  {name}")
                print(f"        anchor matched {text.count(find)} times, expected exactly 1")
                survived += 1
                continue
            open(path, "w").write(text.replace(find, repl))
            binary = os.path.join(td, "mutant")
            if not build(src, binary):
                print(f"SKIP  {name} (mutant did not compile)")
                survived += 1
                continue
            code, broken, out = run_suite(binary)
            if code == 0:
                print(f"SURVIVED  {name}")
                print(f"        the suite still passed -- this check is UNTESTED")
                survived += 1
            elif expect_case not in broken:
                print(f"WRONG-CASE  {name}")
                print(f"        suite failed, but not on {expect_case!r}; broke {sorted(broken)}")
                survived += 1
            else:
                print(f"killed    {name}  ->  case {expect_case!r} failed as required")

    print()
    print(f"{len(MUTATIONS) - survived}/{len(MUTATIONS)} mutations killed")
    return 1 if survived else 0


if __name__ == "__main__":
    raise SystemExit(main())
