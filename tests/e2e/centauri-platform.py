#!/usr/bin/env python3
"""Run the Control/DART implementation against the offline DMA endpoint model."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

REPO = Path(__file__).resolve().parents[2]
CASES = ("success", "identity", "locked", "busy-pre", "busy-after", "allocation",
         "authentication", "duplicate", "sparse-overlap", "overlap", "rom", "cycle",
         "os-stage", "cchi", "radio", "quiet-one", "quiet-all", "unmap-busy",
         "alignment", "va-alignment", "pa-width", "inherited", "page-size", "rom-timeout", "ipc-timeout", "cchi-timeout")


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    fixture = out / "source"
    relative_files = ("drivers/AppleCentauriCommon/CentauriPlatformCore.c",
                      "drivers/AppleCentauriCommon/CentauriPlatformCore.h",
                      "tests/e2e/centauri-platform.c", "tests/e2e/centauri-platform.py")
    for name in relative_files:
        target = fixture / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / name, target)
    core = fixture / relative_files[0]
    test = fixture / relative_files[2]
    binary = out / "platform-e2e"
    compiler = os.environ.get("CC", "clang")
    command = [compiler, "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic",
               "-fsanitize=address,undefined", "-g", "-I" + str(core.parent),
               str(core), str(test), "-o", str(binary)]
    process = subprocess.run(command, capture_output=True, text=True)
    (out / "compile.log").write_text(json.dumps(command) + "\n" + process.stdout + process.stderr)
    process.check_returncode()
    results = []
    for case in CASES:
        process = subprocess.run([str(binary), case], capture_output=True, text=True)
        log = out / (case + ".jsonl")
        log.write_text(process.stdout)
        (out / (case + ".stderr")).write_text(process.stderr)
        process.check_returncode()
        if process.stderr:
            raise RuntimeError(f"diagnostic output in {case}: {process.stderr}")
        result = json.loads(process.stdout.splitlines()[-1])
        if result.get("result") != "passed" or result.get("case") != case:
            raise RuntimeError(f"invalid result for {case}")
        result["transcript_sha256"] = sha(log)
        results.append(result)
    report = {"result": "passed", "hardware_accessed": False, "hardware_qualified": False,
              "scope": "Control/DART core and independent DMA endpoint model, ASan/UBSan",
              "source": str(fixture),
              "sources": {name: sha(fixture / name) for name in relative_files},
              "binary_sha256": sha(binary), "cases": results}
    (out / "platform-result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS: {len(results)} Control/DART scenarios; {out / 'platform-result.json'}")


if __name__ == "__main__":
    main()
