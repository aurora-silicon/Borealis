#!/usr/bin/env python3
"""Execute the read-verification gate against synthetic disks.

Each case asserts BOTH the exit code AND the specific check that must have
fired. Asserting only the exit code would let a case "pass" because the gate
failed for an unrelated reason -- the same shape of mistake as a marker that
names a phase rather than a run.

Cases also assert what must NOT appear, so a gate that failed everything would
not be mistaken for a gate that discriminates.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

PASS, FAIL, UNMOUNTABLE = 0, 1, 2

CASES = [
    dict(
        name="good -- the exact measured layout",
        image="good.img", args=[], code=PASS,
        must=["VERDICT: PASS", "[ OK ] GPT-DISK-GUID", "[ OK ] GPT-COUNT",
              "[ OK ] GPT-BACKUP", "[ OK ] P5-G1-MAGIC", "[ OK ] P4-G1-MAGIC",
              "[ OK ] P3-G4-PATHS", "[ OK ] P5-G3-REREAD"],
        must_not=["[FAIL]", "[UNMT]"],
    ),
    dict(
        name="bpb512 -- reads correct, filesystems declare 512 on a 4Kn disk",
        image="bpb512.img", args=[], code=UNMOUNTABLE,
        must=["VERDICT: READS-OK-BUT-UNMOUNTABLE",
              "[UNMT] P3-BPB-SECTOR", "[UNMT] P5-BPB-SECTOR",
              "[UNMT] P6-BPB-SECTOR",
              "[ OK ] P3-G1-MAGIC", "[ OK ] P5-G1-MAGIC"],
        must_not=["[FAIL]", "VERDICT: PASS"],
    ),
    dict(
        name="off8x -- filesystem content 8x off (wrong-offset reads)",
        image="off8x.img", args=[], code=FAIL,
        # Every partition that should carry a filesystem is listed, so that
        # neutering any single magic-check arm (FAT, NTFS, NTFS-or-FAT, APFS)
        # is caught. Partition 4 is Microsoft Reserved and correctly stays OK.
        must=["VERDICT: FAIL", "NOTHING MAY BE WRITTEN",
              "[FAIL] P1-G1-MAGIC", "[FAIL] P2-G1-MAGIC",
              "[FAIL] P3-G1-MAGIC", "[FAIL] P5-G1-MAGIC",
              "[FAIL] P6-G1-MAGIC", "[FAIL] P7-G1-MAGIC",
              "[FAIL] P8-G1-MAGIC", "[FAIL] P9-G1-MAGIC"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="badgpt -- entry array does not match its stored CRC",
        image="badgpt.img", args=[], code=FAIL,
        must=["[FAIL] GPT-ENT-CRC"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="wrongstart -- Windows partition starts one block late",
        image="wrongstart.img", args=[], code=FAIL,
        must=["[FAIL] P5-START", "[FAIL] P5-SIZE"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="extrapart -- a tenth partition appears",
        image="extrapart.img", args=[], code=FAIL,
        must=["[FAIL] GPT-COUNT"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="msrfs -- Microsoft Reserved suddenly carries a filesystem",
        image="msrfs.img", args=[], code=FAIL,
        must=["[FAIL] P4-G1-MAGIC"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="unknowntype -- a partition type GUID nobody recognises",
        image="unknowntype.img", args=[], code=FAIL,
        must=["[FAIL] P6-TYPE-UNKNOWN"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="pathshift -- the two read paths disagree by one sector",
        image="pathshift.img", args=[], code=FAIL,
        must=["[FAIL] P5-G4-PATHS"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="pathmissing -- the second read path is unavailable",
        image="pathmissing.img", args=[], code=FAIL,
        must=["[FAIL] P7-G4-PATHS"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="unmeasured sector size must refuse, not assume the default",
        image="good.img", args=["--unmeasured-sector"], code=FAIL,
        must=["[FAIL] SECTOR-MEASURED", "NEVER READ", "VERDICT: FAIL"],
        must_not=["VERDICT: PASS", "[ OK ] SECTOR"],
    ),
    dict(
        name="repartitioned disk -- one named LAYOUT-IDENTITY failure, not a pile",
        image="repartitioned.img", args=[], code=FAIL,
        must=["[FAIL] LAYOUT-IDENTITY", "is NOT the disk this gate was built for",
              "STALE", "--survey",
              "[skip] P1 layout comparison",
              # the read checks are layout-independent and MUST still run
              "[ OK ] P1-G1-MAGIC", "[ OK ] P3-G1-MAGIC",
              "[ OK ] P1-G3-REREAD", "[ OK ] P1-G4-PATHS"],
        # the per-partition layout mismatches must be SUPPRESSED: they are true
        # but meaningless against a different disk, and they read like damage
        must_not=["[FAIL] P1-START", "[FAIL] P1-SIZE", "[FAIL] P1-TYPE",
                  "VERDICT: PASS"],
    ),
    dict(
        name="survey measures a disk it has no pin for, and never judges layout",
        image="repartitioned.img", args=["--survey"], code=PASS,
        must=["SURVEY (measure, do not judge)", "PASTE-READY PIN",
              "EXPECT_PART_COUNT: u32 = 5",
              "0A1B2C3D-4E5F-4061-8273-8495A6B7C8D9",
              "BPB bytes/sector"],
        must_not=["LAYOUT-IDENTITY", "[FAIL]"],
    ),
    dict(
        name="survey on the pinned disk regenerates the pinned identity",
        image="good.img", args=["--survey"], code=PASS,
        must=["EXPECT_DISK_GUID = \"F6C7D874-116F-4156-AD0B-CF6D313330FB\"",
              "EXPECT_PART_COUNT: u32 = 9",
              ".start_lba = 59139840, .blocks = 48827904"],
        must_not=["[FAIL]"],
    ),
    dict(
        name="a partition beyond the source table is FAILED, never silently skipped",
        image="manypart.img", args=[], code=FAIL,
        must=["[FAIL] P16-G4-PATHS", "is beyond this build's per-partition source table",
              "was NOT performed"],
        must_not=["VERDICT: PASS"],
    ),
    dict(
        name="reread -- the same LBA read twice returns different bytes",
        image="good.img", args=["--fail-second-read"], code=FAIL,
        must=["[FAIL] P1-G3-REREAD", "[FAIL] P5-G3-REREAD"],
        must_not=["VERDICT: PASS"],
    ),
]


def main() -> int:
    # Overridable so mutation-testing can point the same suite at a
    # deliberately broken build of the gate.
    binary = os.environ.get("AURORA_READGATE_BIN",
                            os.path.join(ROOT, "build", "readgate_host"))
    images = os.environ.get("AURORA_READGATE_IMAGES",
                            os.path.join(HERE, "images"))
    if not os.path.exists(binary):
        print("missing", binary, "-- run build-readgate.sh first")
        return 2

    failures = 0
    for case in CASES:
        img = os.path.join(images, case["image"])
        proc = subprocess.run([binary, img] + case["args"],
                              capture_output=True, text=True)
        out = proc.stdout
        problems = []
        if proc.returncode != case["code"]:
            problems.append(f"exit {proc.returncode}, want {case['code']}")
        for m in case["must"]:
            if m not in out:
                problems.append(f"missing {m!r}")
        for m in case["must_not"]:
            if m in out:
                problems.append(f"unexpected {m!r}")
        if problems:
            failures += 1
            print(f"FAIL  {case['name']}")
            for p in problems:
                print(f"        {p}")
            tail = [ln for ln in out.splitlines()
                    if "[FAIL]" in ln or "[UNMT]" in ln or "VERDICT" in ln]
            for ln in tail[:12]:
                print(f"        | {ln}")
        else:
            print(f"ok    {case['name']}")

    print()
    print(f"{len(CASES) - failures}/{len(CASES)} cases passed")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
